// XeGfxIntelFramebuffer: Apple's IONDRVFramebuffer under a class name with "Intel" in it. CoreDisplay picks the GPU
// vendor from the IOFramebuffer class name, and IONDRVFramebuffer reads as no vendor, which turns IOPresentment off
// for WindowServer (I-108). Lives in the AuxKC because IONDRVSupport is in the system collection.
// <wtl> fork: nvgfx | author: watchthelight </wtl>
#include <IOKit/ndrvsupport/IONDRVFramebuffer.h>
#include <IOKit/ndrvsupport/IOMacOSVideo.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <mach/mach_time.h>
#include <kern/thread_call.h>
#include <kern/clock.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLocks.h>

#define XIFBLOG(fmt, ...) IOLog("XeGfxIntelFB: " fmt "\n", ##__VA_ARGS__)

// Boot guard as in NMIntelFB: each start counts in NVRAM, 120 s of uptime after start clears it, and two counted starts
// in a row make probe decline so IONDRVFramebuffer drives the panel again. Boot-arg -xeintelfboff declines always.
#define XIFB_GUARD_VAR "xeintelfb-starts"
// About This Mac shows "model" followed by the VRAM size; name the chip generation and graphics architecture
static const char *xifbModelName(uint16_t dev)
{
    switch (dev) {
    case 0xa78b: return "Intel Raptor Lake UHD";
    case 0x7d67: case 0x7d41: return "Intel Arrow Lake Xe-LPG";
    case 0x7d51: case 0x7dd1: return "Intel Arrow Lake Xe-LPG+";
    case 0x7d40: case 0x7d45: case 0x7d55: case 0x7dd5: return "Intel Meteor Lake Xe-LPG";
    default: return "Intel Xe Graphics";
    }
}
static unsigned xifbGuardStarts(IORegistryEntry *o)
{
    OSObject *v = o->copyProperty(XIFB_GUARD_VAR); OSData *d = OSDynamicCast(OSData, v);
    unsigned n = (d && d->getLength() >= 1) ? *(const unsigned char *)d->getBytesNoCopy() : 0;
    if (v) v->release();
    return n;
}
static bool xifbGuardTripped()
{
    IORegistryEntry *o = IORegistryEntry::fromPath("/options", gIODTPlane); if (!o) return false;
    bool t = xifbGuardStarts(o) >= 2; o->release(); return t;
}
static void xifbGuardCount()
{
    IORegistryEntry *o = IORegistryEntry::fromPath("/options", gIODTPlane); if (!o) return;
    unsigned char n = (unsigned char)(xifbGuardStarts(o) + 1);
    if (OSData *d = OSData::withBytes(&n, 1)) { if (o->setProperty(XIFB_GUARD_VAR, d)) XIFBLOG("boot guard: start %u without WindowServer so far (off after 2)", n); d->release(); }
    o->release();
}
static void xifbGuardClear()
{
    IORegistryEntry *o = IORegistryEntry::fromPath("/options", gIODTPlane); if (!o) return;
    // removeProperty did not reach NVRAM (N-283); a zero count does, the same way the count itself is written
    // every start arms its own clear: a once-per-boot clear left a second start of the same boot counted (I-141)
    unsigned char z = 0;
    if (OSData *d = OSData::withBytes(&z, 1)) { if (o->setProperty(XIFB_GUARD_VAR, d)) XIFBLOG("boot guard cleared: still up 120 s after start"); d->release(); }
    o->release();
}

// kmutil places a kext in a kernel collection only with a _kmod_info symbol (Xcode generates it; this build does not)
#include <mach/kmod.h>
extern "C" kern_return_t _start(kmod_info_t *ki, void *d); extern "C" kern_return_t _stop(kmod_info_t *ki, void *d);
extern "C" { KMOD_EXPLICIT_DECL(org.watchthelight.XeGfxIntelFB, "0.12", _start, _stop) }
extern "C" kern_return_t _start(kmod_info_t *ki, void *d) { return KERN_SUCCESS; }
extern "C" kern_return_t _stop(kmod_info_t *ki, void *d)  { return KERN_SUCCESS; }


// The panel's EDID over the eDP AUX channel (AUX A, display version 14 layout), which the firmware left powered for
// its own modeset. Without it macOS sees "Unknown Display" and none of the panel's overrides (name, HiDPI sizes) apply.
#define XIFB_AUX_CTL  0x64010
#define XIFB_AUX_DATA 0x64014
static volatile uint32_t *gRegs;
static uint32_t xr(uint32_t o) { return gRegs[o / 4]; }
static void xw(uint32_t o, uint32_t v) { gRegs[o / 4] = v; }
static int xifbAux(const uint8_t *tx, int ntx, uint8_t *rx, int nrx)
{
    for (int i = 0; i < 100 && (xr(XIFB_AUX_CTL) & (1u << 31)); i++) IODelay(100);
    if (xr(XIFB_AUX_CTL) & (1u << 31)) return -1;
    for (int i = 0; i < ntx; i += 4) {
        uint32_t v = 0;
        for (int j = 0; j < 4 && i + j < ntx; j++) v |= (uint32_t)tx[i + j] << (24 - 8 * j);
        xw(XIFB_AUX_DATA + i, v);
    }
    // send busy, done, irq, timeout/receive error clears, max timeout, size, sync pulses 18 and 32, power request kept
    uint32_t ctl = (1u << 31) | (1u << 30) | (1u << 29) | (1u << 28) | (3u << 26) | (1u << 25) | ((uint32_t)ntx << 20) |
                   ((18u - 1) << 5) | (32u - 1) | (1u << 19);
    xw(XIFB_AUX_CTL, ctl);
    uint32_t st = 0;
    for (int i = 0; i < 200; i++) { st = xr(XIFB_AUX_CTL); if (!(st & (1u << 31))) break; IODelay(50); }
    xw(XIFB_AUX_CTL, st | (1u << 30) | (1u << 28) | (1u << 25));
    if ((st & (1u << 31)) || (st & ((1u << 28) | (1u << 25)))) return -1;
    int n = (st >> 20) & 0x1f; if (n > nrx) n = nrx;
    for (int i = 0; i < n; i++) rx[i] = (uint8_t)(xr(XIFB_AUX_DATA + (i & ~3)) >> (24 - 8 * (i & 3)));
    return n;
}
// one I2C-over-AUX transfer to the EDID address 0x50, retried while the sink defers
static int xifbI2c(uint8_t req, const uint8_t *data, int nd, uint8_t *rx, int nrx)
{
    uint8_t tx[20] = { (uint8_t)(req << 4), 0, 0x50, (uint8_t)(nd ? nd - 1 : (nrx > 1 ? nrx - 2 : 0)) };
    int ntx = (nd || nrx > 1) ? 4 : 3;
    for (int i = 0; i < nd; i++) tx[ntx++] = data[i];
    for (int t = 0; t < 7; t++) {
        int n = xifbAux(tx, ntx, rx, nrx);
        if (n >= 1 && !(rx[0] & 0xf0)) return n;
        IODelay(500);
    }
    return -1;
}
static bool xifbReadEdid(uint8_t *edid, int *len)
{
    uint8_t off = 0, rx[17];
    if (xifbI2c(0x4, &off, 1, rx, 1) < 1) return false;    // write, middle of transaction: offset 0
    int want = 128;
    for (int pos = 0; pos < want; pos += 16) {
        if (xifbI2c(0x5, nullptr, 0, rx, 17) != 17) return false;
        bcopy(rx + 1, edid + pos, 16);
        if (pos == 112) want = edid[126] ? 256 : 128;       // base block plus at most one extension (no segment pointer)
    }
    xifbI2c(0x1, nullptr, 0, rx, 1);                        // stop
    static const uint8_t hdr[8] = { 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0 };
    if (memcmp(edid, hdr, 8)) return false;
    for (int b = 0; b < want; b += 128) { uint8_t c = 0; for (int i = 0; i < 128; i++) c += edid[b + i]; if (c) return false; }
    *len = want;
    return true;
}
#include "../XeGfxAGDC/nvrm-agdc-k5.h"   // the timing record XeGfxAGDC reads from this framebuffer ("NVRMTiming")

// pipe A's frame counter over about half a second: the refresh rate the firmware's mode runs at, in 16.16
static uint32_t xifbMeasureHz()
{
    const uint32_t fc = 0x70040;
    uint32_t a = xr(fc), b = a;
    for (int i = 0; i < 100 && (b = xr(fc)) == a; i++) IODelay(500);
    if (b == a) return 0;
    uint64_t t0 = mach_absolute_time(); IOSleep(500);
    uint32_t c = xr(fc); for (int i = 0; i < 100 && xr(fc) == c; i++) IODelay(100);
    uint64_t t1 = mach_absolute_time(), ns; absolutetime_to_nanoseconds(t1 - t0, &ns);
    uint32_t frames = xr(fc) - b;
    return ns ? (uint32_t)(((uint64_t)frames << 16) * 1000000000ull / ns) : 0;
}
// the EDID detailed timing nearest the measured rate, so the reported refresh is the panel's exact one
static uint32_t xifbSnapHz(const uint8_t *e, int len, uint32_t meas, const uint8_t **pick = nullptr)
{
    uint32_t best = meas, bd = ~0u;
    const uint8_t *bp = nullptr;
    auto dtd = [&](const uint8_t *d) {
        uint32_t clk = (d[0] | d[1] << 8) * 10000u; if (!clk) return;
        uint32_t ht = d[2] | (d[4] & 0xf0) << 4, hb = d[3] | (d[4] & 0x0f) << 8;
        uint32_t vt = d[5] | (d[7] & 0xf0) << 4, vb = d[6] | (d[7] & 0x0f) << 8;
        uint64_t tot = (uint64_t)(ht + hb) * (vt + vb); if (!tot) return;
        uint32_t hz = (uint32_t)(((uint64_t)clk << 16) / tot), d0 = hz > meas ? hz - meas : meas - hz;
        if (d0 < bd) { bd = d0; best = hz; bp = d; }
    };
    for (int i = 0; i < 4; i++) dtd(e + 54 + 18 * i);
    if (len >= 256 && e[128] == 0x02) for (int o = e[130]; o >= 4 && o + 18 <= 127; o += 18) dtd(e + 128 + o);
    const bool off = meas && bd > meas / 50;
    if (pick) *pick = off ? nullptr : bp;
    return off ? meas : best;    // more than 2 % off: keep the measurement
}
// the chosen detailed timing as the record AGDC answers kAGDCLinkConfig from: what this panel says about itself
static void xifbTimingRecord(const uint8_t *d, uint32_t *t)
{
    uint32_t clk = (d[0] | d[1] << 8) * 10000u;
    uint32_t ha = d[2] | (d[4] & 0xf0) << 4, hb = d[3] | (d[4] & 0x0f) << 8;
    uint32_t va = d[5] | (d[7] & 0xf0) << 4, vb = d[6] | (d[7] & 0x0f) << 8;
    uint32_t hso = d[8] | (d[11] & 0xc0) << 2, hsw = d[9] | (d[11] & 0x30) << 4;
    uint32_t vso = d[10] >> 4 | (d[11] & 0x0c) << 2, vsw = (d[10] & 0x0f) | (d[11] & 0x03) << 4;
    const bool separate = (d[17] & 0x18) == 0x18;
    t[NVK5_T_TAG] = NVK5_TIMING_TAG; t[NVK5_T_PCLK] = clk;
    t[NVK5_T_HVIS] = ha; t[NVK5_T_HSS] = ha + hso; t[NVK5_T_HSE] = ha + hso + hsw; t[NVK5_T_HTOT] = ha + hb;
    t[NVK5_T_VVIS] = va; t[NVK5_T_VSS] = va + vso; t[NVK5_T_VSE] = va + vso + vsw; t[NVK5_T_VTOT] = va + vb;
    t[NVK5_T_REFRESH_MHZ] = (uint32_t)((uint64_t)clk * 1000 / ((uint64_t)(ha + hb) * (va + vb)));
    t[NVK5_T_HSYNCPOS] = separate && (d[17] & 0x02); t[NVK5_T_VSYNCPOS] = separate && (d[17] & 0x04);
}


// Hardware cursor on pipe A's cursor plane. Without one IOFramebuffer draws a software cursor, every move damages a
// rect around it, and WindowServer recomposites blurred window backdrops there (the I-119 square).
// The GOP maps a GGTT block for its framebuffer (0xff000000 on the Legion, 0xff600000 on another laptop's firmware, so
// the address is read from PLANE_SURF, not assumed). Our 64 pages at XIFB_CUR_GGTT lie in i915's reserved top of GGTT, so
// pointing them at our own pages leaves everything else alone as long as the GOP block ends below them (curSetup checks).
#define XIFB_CUR_DIM   256u
#define XIFB_CUR_GGTT  0xfffa0000u
#define XIFB_GSM       0x800000u                     // GGTT PTEs in BAR0
#define XIFB_CUR_CTL   0x70080
#define XIFB_CUR_BASE  0x70084
#define XIFB_CUR_POS   0x70088
#define XIFB_CUR_WM0   0x70140
#define XIFB_CUR_SAGV  0x70158
#define XIFB_CUR_BUF   0x7017c
#define XIFB_P1_BUF    0x7027c
#define XIFB_P1_SURF   0x7019c
// PLANE_CTL_1_A, PLANE_STRIDE_1_A and PLANE_SIZE_1_A (i915 intel_display_regs.h; same offsets as REG_PLANE_*_1A in
// shim/include/xg_fbreloc.h). Used only to find where the firmware framebuffer ends.
#define XIFB_P1_CTL    0x70180
#define XIFB_P1_STRIDE 0x70188
#define XIFB_P1_SIZE   0x70190

// Panel backlight: the PCH PWM that i915 drives on Cannon Point and later (cnp_set_backlight). The GOP leaves it
// running at the VBT's frequency, so only the duty cycle is written here. macOS does the rest by itself once the
// framebuffer says it has a built-in LCD: IOGraphics attaches AppleBacklightDisplay, and AppleBacklight's panel
// handler (matched on the PNLF ACPI device) talks to the framebuffer through the 'bklt' and 'bksv' attributes.
// Brightness keys, the Displays slider and dimming all go through that.
#define XIFB_BL_CTL     0xc8250                      // bit 31: PWM enabled
#define XIFB_BL_PERIOD  0xc8254
#define XIFB_BL_DUTY    0xc8258
#define XIFB_BL_MAX     0xffffu                      // AppleBacklight keeps its level table in 16 bits
#define XIFB_ATTR_BKLT  0x626b6c74u                  // 'bklt'
#define XIFB_ATTR_BKSV  0x626b7376u                  // 'bksv'

// Vblank. Apple's boot NDRV has no vertical blank interrupt, so IOGraphics never got one and macOS paced the whole
// desktop at its 30 Hz fallback. The GPU's interrupt belongs to XeGfx, which enables pipe A's vblank for us and calls
// back from it ("xgVblank"). IOGraphics turns it on only now and then to resynchronise (vblThrottle, which needs the
// detailed timing below), so this costs next to nothing when idle.
#define XIFB_VBL_SLOTS  4

class XeGfxIntelFramebuffer : public IONDRVFramebuffer {
    OSDeclareDefaultStructors(XeGfxIntelFramebuffer)
    uint8_t fEdid[256]; int fEdidLen = 0; uint32_t fHz16 = 0;
    IOMemoryMap *fMmio = nullptr; volatile uint32_t *fR = nullptr;
    IOBufferMemoryDescriptor *fCurMem = nullptr; IOMemoryMap *fCurMap = nullptr; uint32_t *fCurKva = nullptr;
    uint64_t fCurPte[XIFB_CUR_DIM * XIFB_CUR_DIM * 4 / 4096] = {};
    IOSimpleLock *fCurLock = nullptr; bool fCurReady = false, fCurDdb = false, fCurOn = false;
    uint16_t fDevice = 0; uint32_t fDdbStart = 0, fDdbLast = 0;
    // g15: what differs between display engines, as i915 does it. Meteor/Arrow Lake (0x7dxx) put a PAT index in GGTT
    // PTEs (mtl_ggtt_pte_encode; everything older sets only "present", gen8_ggtt_pte_encode)
    bool isMtl() const { return (fDevice & 0xff00) == 0x7d00; }
    // Tiger Lake, Rocket Lake and Alder/Raptor Lake-S are display 12, with no SAGV watermark registers
    // (HAS_HW_SAGV_WM is display 13 and later): there 0x70158 is cursor watermark level 6
    bool isDisplay12() const {
        const uint16_t d = fDevice & 0xfff0;
        return (fDevice & 0xff00) == 0x9a00 || (fDevice & 0xff00) == 0x4c00 || d == 0x4680 || d == 0x4690 || d == 0xa780;
    }
    uint32_t rd(uint32_t o) { return fR[o / 4]; }
    void wr(uint32_t o, uint32_t v) { fR[o / 4] = v; }
    void waitFrame() { uint32_t a = rd(0x70040); for (int i = 0; i < 50 && rd(0x70040) == a; i++) IODelay(500); }
    // our PTEs, rewritten when anything else changed them; PAT index 2 (uncached) like i915 gives scanout on MTL
    void curPtes() {
        volatile uint64_t *g = (volatile uint64_t *)((volatile uint8_t *)fR + XIFB_GSM) + (XIFB_CUR_GGTT >> 12);
        bool chg = false;
        for (unsigned i = 0; i < sizeof fCurPte / sizeof fCurPte[0]; i++) if (g[i] != fCurPte[i]) { g[i] = fCurPte[i]; chg = true; }
        if (chg) { wr(0x101008, 1); (void)rd(0x101008); }
    }
    bool curSetup() {
        int off = 0;
        if (PE_parse_boot_argn("-xeintelfbnohwc", &off, sizeof off) || !fR) return false;
        // Accept the GOP's framebuffer wherever the firmware put it, as long as it ends below our cursor pages. The block
        // is PLANE_SURF (page aligned base) for PLANE_STRIDE (64 byte units, linear) times PLANE_SIZE height (field is
        // height - 1, bits 31:16) bytes, the same arithmetic as fbr_target_scanned() in xg_fbreloc.h. A tiled plane has
        // another stride unit, so it is refused rather than guessed at. The idea of not pinning the address comes from a
        // public fork's 0.9.5 (a laptop whose GOP sits at 0xff600000); this check is our own.
        // g15: plane 1's DBUF allocation is whatever the firmware gave it, read as i915 does (skl_ddb_entry_init_from_hw:
        // start in bits 11:0, last block in bits 27:16). All 2048 blocks on the Legion, 1024-2047 here (Raptor Lake-S).
        // curDdb() carves the cursor's 32 blocks from its end. A GOP framebuffer at GGTT 0 is also valid.
        const uint32_t surf = rd(XIFB_P1_SURF), pctl = rd(XIFB_P1_CTL);
        const uint64_t fbBytes = ((uint64_t)(rd(XIFB_P1_STRIDE) & 0x7ffu) * 64u) * (((rd(XIFB_P1_SIZE) >> 16) & 0xffffu) + 1u);
        const uint64_t fbEnd = (uint64_t)surf + ((fbBytes + 0xfffu) & ~0xfffull);
        const bool tiled = (pctl & (7u << 10)) != 0;                       // PLANE_CTL_TILED bits 12:10, 0 is linear
        const bool overlap = !fbBytes || fbEnd > XIFB_CUR_GGTT;      // the block must end at or below our 64 pages (also refuses one above)
        const uint32_t ddb = rd(XIFB_P1_BUF);
        fDdbStart = ddb & 0xfffu; fDdbLast = (ddb >> 16) & 0xfffu;
        if (rd(XIFB_CUR_CTL) || (surf & 0xfffu) || tiled || overlap || fDdbLast < fDdbStart + 255u) {
            XIFBLOG("hw cursor off: display not as the GOP left it (cur %08x surf %08x end %llx buf %08x ctl %08x)", rd(XIFB_CUR_CTL),
                    surf, (unsigned long long)fbEnd, ddb, pctl);
            return false;
        }
        const size_t bytes = XIFB_CUR_DIM * XIFB_CUR_DIM * 4;
        fCurMem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, kIODirectionInOut, bytes, 0x7ffffff000ull);
        if (!fCurMem || fCurMem->prepare() != kIOReturnSuccess) { XIFBLOG("hw cursor off: no memory"); return false; }
        fCurMap = fCurMem->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
        if (!fCurMap) { XIFBLOG("hw cursor off: no mapping"); return false; }
        fCurKva = (uint32_t *)fCurMap->getVirtualAddress();
        for (unsigned i = 0; i < sizeof fCurPte / sizeof fCurPte[0]; i++) {
            IOByteCount len = 0; addr64_t pa = fCurMem->getPhysicalSegment((IOByteCount)i * 4096, &len, kIOMemoryMapperNone);
            if (!pa || (pa & 0xfff)) { XIFBLOG("hw cursor off: page %u at %llx", i, (unsigned long long)pa); return false; }
            fCurPte[i] = pa | 1 | (isMtl() ? (1ull << 53) : 0);
        }
        bzero(fCurKva, bytes); __asm__ __volatile__("sfence" ::: "memory");
        fCurLock = IOSimpleLockAlloc();
        fCurReady = fCurLock != nullptr;
        XIFBLOG("hw cursor ready: %ux%u ARGB at GGTT %08x, firmware framebuffer %08x-%llx, DBUF %u-%u", XIFB_CUR_DIM,
                XIFB_CUR_DIM, XIFB_CUR_GGTT, surf, (unsigned long long)fbEnd, fDdbStart, fDdbLast);
        return fCurReady;
    }
    // the cursor takes the last 32 blocks of plane 1's allocation (i915's single-pipe cursor share)
    void curDdb() {
        if (fCurDdb) return;
        wr(XIFB_P1_BUF, ((fDdbLast - 32u) << 16) | fDdbStart); wr(XIFB_P1_SURF, rd(XIFB_P1_SURF)); waitFrame(); waitFrame();
        wr(XIFB_CUR_BUF, (fDdbLast << 16) | (fDdbLast - 31u));
        wr(XIFB_CUR_WM0, (1u << 31) | (3u << 14) | 8u);
        if (!isDisplay12()) wr(XIFB_CUR_SAGV, (1u << 31) | (6u << 14) | 16u);
        fCurDdb = true;
    }
    void curRegs(SInt32 x, SInt32 y, bool on) {
        uint32_t pos = (x < 0 ? (1u << 15) | (uint32_t)(-x & 0xfff) : (uint32_t)(x & 0xfff)) |
                       (y < 0 ? (1u << 31) | ((uint32_t)(-y & 0xfff) << 16) : ((uint32_t)(y & 0xfff) << 16));
        wr(XIFB_CUR_POS, pos);
        wr(XIFB_CUR_CTL, on ? (1u << 14) | 0x23u : 0);  // trickle feed off, 256x256 ARGB (0x27 is 64x64)
        wr(XIFB_CUR_BASE, XIFB_CUR_GGTT);                // arms CTL, POS, WM and BUF_CFG
    }
    SInt32 fCurX = 0, fCurY = 0; bool fCurVis = false, fCurImg = false;
    uint32_t fBlPeriod = 0;                          // 0: no backlight control, the display stays an external one
    uint32_t fT[NVK5_TIMING_WORDS] = {};             // the panel's detailed timing from its EDID
    bool fTimingOk = false;
    struct Vbl { IOFBInterruptProc proc; OSObject *target; void *ref; volatile bool on; };
    Vbl fVbl[XIFB_VBL_SLOTS] = {};
    IOService *fXe = nullptr;
    const OSSymbol *fXeVblank = nullptr;
    IOLock *fVblLock = nullptr;          // slot changes and the on/off write they lead to, as one step
    // the slot an interrupt reference from registerForInterruptType points at, or null for the superclass's own
    Vbl *vblSlot(void *ref) {
        for (auto &v : fVbl) if (ref == &v) return &v;
        return nullptr;
    }
    static void vblIrq(void *me_) {
        XeGfxIntelFramebuffer *me = (XeGfxIntelFramebuffer *)me_;
        // XeGfx calls from its interrupt work loop; read the pointer once, a client may be unregistering
        for (auto &v : me->fVbl) {
            IOFBInterruptProc proc = __atomic_load_n(&v.proc, __ATOMIC_ACQUIRE);
            if (proc && v.on) proc(v.target, v.ref);
        }
    }
    // the interrupt runs while any client wants it; false until XeGfx is up. Called with fVblLock held.
    bool vblUpdate() {
        bool on = false;
        for (auto &v : fVbl) on |= v.proc && v.on;
        if (!fXe)
            if (OSDictionary *m = serviceMatching("XeGfxResident")) { fXe = copyMatchingService(m); m->release(); }
        if (!fXeVblank) fXeVblank = OSSymbol::withCStringNoCopy("xgVblank");
        return fXe && fXeVblank && fXe->callPlatformFunction(fXeVblank, false, (void *)&XeGfxIntelFramebuffer::vblIrq, this,
                                                             (void *)(uintptr_t)on, nullptr) == kIOReturnSuccess;
    }
    // only where it was verified (display 12) and only if the firmware left the PWM running
    void blSetup() {
        int off = 0;
        if (PE_parse_boot_argn("-xeintelfbnobl", &off, sizeof off) || !fR || !isDisplay12()) return;
        const uint32_t ctl = rd(XIFB_BL_CTL), period = rd(XIFB_BL_PERIOD);
        if (!(ctl & (1u << 31)) || !period || period == ~0u) {
            XIFBLOG("backlight off: PWM not as expected (ctl %08x period %u)", ctl, period);
            return;
        }
        fBlPeriod = period;
        XIFBLOG("backlight ready: PWM period %u, duty %u", period, rd(XIFB_BL_DUTY));
    }
public:
    IOReturn getAttribute(IOSelect attr, uintptr_t *value) override {
        if (attr == kIOHardwareCursorAttribute) { if (value) *value = fCurReady; return kIOReturnSuccess; }
        if (fBlPeriod && attr == XIFB_ATTR_BKSV && value) {
            uint64_t duty = rd(XIFB_BL_DUTY); if (duty > fBlPeriod) duty = fBlPeriod;
            *value = (uintptr_t)(duty * XIFB_BL_MAX / fBlPeriod);
            return kIOReturnSuccess;
        }
        return IONDRVFramebuffer::getAttribute(attr, value);
    }
    IOReturn setCursorImage(void *img) override {
        if (!fCurReady) return IONDRVFramebuffer::setCursorImage(img);
        const size_t bytes = XIFB_CUR_DIM * XIFB_CUR_DIM * 4;
        uint32_t *st = (uint32_t *)IOMalloc(bytes); if (!st) return kIOReturnNoMemory;
        bzero(st, bytes);
        IOHardwareCursorDescriptor d; bzero(&d, sizeof d);
        d.majorVersion = kHardwareCursorDescriptorMajorVersion; d.minorVersion = kHardwareCursorDescriptorMinorVersion;
        d.width = XIFB_CUR_DIM; d.height = XIFB_CUR_DIM; d.bitDepth = 32; d.supportedSpecialEncodings = kTransparentEncodedPixel;
        IOHardwareCursorInfo ci; bzero(&ci, sizeof ci);
        ci.majorVersion = kHardwareCursorInfoMajorVersion; ci.minorVersion = kHardwareCursorInfoMinorVersion;
        ci.hardwareCursorData = (UInt8 *)st;
        bool ok = convertCursorImage(img, &d, &ci) && ci.cursorWidth && ci.cursorHeight &&
                  ci.cursorWidth <= XIFB_CUR_DIM && ci.cursorHeight <= XIFB_CUR_DIM;
        if (ok) {
            // premultiplied ARGB, rows of 256 pixels
            for (unsigned y = 0; y < XIFB_CUR_DIM; y++)
                for (unsigned x = 0; x < XIFB_CUR_DIM; x++) {
                    uint32_t p = (y < ci.cursorHeight && x < ci.cursorWidth) ? st[y * ci.cursorWidth + x] : 0, a = p >> 24;
                    uint32_t r = (((p >> 16) & 255) * a + 127) / 255, g = (((p >> 8) & 255) * a + 127) / 255, b = ((p & 255) * a + 127) / 255;
                    fCurKva[y * XIFB_CUR_DIM + x] = (a << 24) | (r << 16) | (g << 8) | b;
                }
            __asm__ __volatile__("sfence" ::: "memory");
        }
        IOFree(st, bytes);
        static unsigned n; if (++n <= 4) XIFBLOG("hw cursor image %u: %s %ux%u", n, ok ? "ok" : "declined", (unsigned)ci.cursorWidth, (unsigned)ci.cursorHeight);
        if (!ok) return kIOReturnUnsupported;
        curDdb();   // once: waits two frames, so here (thread context) and not in setCursorState
        IOInterruptState is = IOSimpleLockLockDisableInterrupt(fCurLock);
        curPtes(); fCurImg = true; if (fCurDdb) curRegs(fCurX, fCurY, fCurVis);
        IOSimpleLockUnlockEnableInterrupt(fCurLock, is);
        return kIOReturnSuccess;
    }
    IOReturn setCursorState(SInt32 x, SInt32 y, bool visible) override {
        if (!fCurReady) return IONDRVFramebuffer::setCursorState(x, y, visible);
        IOInterruptState is = IOSimpleLockLockDisableInterrupt(fCurLock);
        fCurX = x; fCurY = y; fCurVis = visible;
        if (fCurDdb) curRegs(x, y, visible && fCurImg);
        IOSimpleLockUnlockEnableInterrupt(fCurLock, is);
        static unsigned n; if (++n <= 3) XIFBLOG("hw cursor state %u: %d,%d %s", n, (int)x, (int)y, visible ? "shown" : "hidden");
        return kIOReturnSuccess;
    }
    IOService *probe(IOService *provider, SInt32 *score) override {
        int off = 0;
        if (PE_parse_boot_argn("-xeintelfboff", &off, sizeof off)) { XIFBLOG("off by boot-arg"); return nullptr; }
        if (xifbGuardTripped()) { XIFBLOG("boot guard tripped (two starts without WindowServer): declining"); return nullptr; }
        return IONDRVFramebuffer::probe(provider, score);
    }
    bool start(IOService *provider) override {
        xifbGuardCount();
        if (IOPCIDevice *d = OSDynamicCast(IOPCIDevice, provider)) fDevice = d->configRead16(kIOPCIConfigDeviceID);
        // System Profiler names the GPU from the PCI device's "model"; without it About This Mac shows a bare "Display"
        if (!provider->getProperty("model")) {
            IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
            const char *model = xifbModelName(pci ? pci->configRead16(kIOPCIConfigDeviceID) : 0);
            if (OSData *m = OSData::withBytes(model, (unsigned)strlen(model) + 1)) { provider->setProperty("model", m); m->release(); }
        }
        // System Profiler shows VRAM,totalMB of an Intel PCI device as "VRAM (Dynamic, Max)", else the 15 MB GOP
        // framebuffer. Same size ANV gives its heap: 3/4 of RAM above 4 GB, half below. xeintelfbvram=<MB> overrides.
        if (!provider->getProperty("VRAM,totalMB")) {
            uint32_t mb = 0;
            if (!PE_parse_boot_argn("xeintelfbvram", &mb, sizeof mb)) {
                uint64_t ram = 0; size_t len = sizeof ram;
                if (!sysctlbyname("hw.memsize", &ram, &len, nullptr, 0) && ram)
                    mb = (uint32_t)((ram <= (4ull << 30) ? ram / 2 : ram / 4 * 3) >> 20);
            }
            if (mb) { provider->setProperty("VRAM,totalMB", (unsigned long long)mb, 32); XIFBLOG("VRAM,totalMB %u", mb); }
        }
        // the guard is for boots that hang: still running 120 s after start clears it. IOGraphics keeps the
        // WindowServer-active attribute and WindowServer's connection skips newUserClient here (N-282 to N-284)
        static thread_call_t tc;
        if (!tc) tc = thread_call_allocate([](thread_call_param_t, thread_call_param_t) { xifbGuardClear(); }, nullptr);
        if (tc) { uint64_t dl; clock_interval_to_deadline(120, kSecondScale, &dl); thread_call_enter_delayed(tc, dl); }
        if (IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider)) {
            int off = 0;
            if (!PE_parse_boot_argn("-xeintelfbnoedid", &off, sizeof off))
                if (IOMemoryMap *m = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0)) {
                    gRegs = (volatile uint32_t *)m->getVirtualAddress();
                    if (xifbReadEdid(fEdid, &fEdidLen))
                        XIFBLOG("EDID %d B, maker %02x%02x product %02x%02x, %ux%u mm", fEdidLen, fEdid[8], fEdid[9], fEdid[11],
                                fEdid[10], fEdid[21] * 10, fEdid[22] * 10);
                    else { fEdidLen = 0; XIFBLOG("EDID: AUX A read failed, the display stays unnamed"); }
                    uint32_t meas = xifbMeasureHz();
                    const uint8_t *dtd = nullptr;
                    fHz16 = fEdidLen ? xifbSnapHz(fEdid, fEdidLen, meas, &dtd) : meas;
                    if (dtd) {
                        uint32_t t[NVK5_TIMING_WORDS];
                        xifbTimingRecord(dtd, t);
                        bcopy(t, fT, sizeof fT);
                        int novbl = 0;
                        fTimingOk = !PE_parse_boot_argn("-xeintelfbnovbl", &novbl, sizeof novbl) && t[NVK5_T_PCLK] != 0;
                        if (OSData *rec = OSData::withBytes(t, sizeof t)) { setProperty("NVRMTiming", rec); rec->release(); }
                        XIFBLOG("timing from EDID: %ux%u total %ux%u pixel clock %u", t[NVK5_T_HVIS], t[NVK5_T_VVIS],
                                t[NVK5_T_HTOT], t[NVK5_T_VTOT], t[NVK5_T_PCLK]);
                    }
                    XIFBLOG("refresh measured %u.%02u Hz, reported %u.%02u Hz", meas >> 16, ((meas & 0xffff) * 100) >> 16,
                            fHz16 >> 16, ((fHz16 & 0xffff) * 100) >> 16);
                    gRegs = nullptr; fMmio = m; fR = (volatile uint32_t *)m->getVirtualAddress();
                }
        }
        if (!curSetup()) fCurReady = false;
        blSetup();
        if (!fVblLock) fVblLock = IOLockAlloc();
        return IONDRVFramebuffer::start(provider);
    }
    bool hasDDCConnect(IOIndex ci) override { return fEdidLen ? true : IONDRVFramebuffer::hasDDCConnect(ci); }
    IOReturn getDDCBlock(IOIndex ci, UInt32 block, IOSelect type, IOOptionBits opt, UInt8 *data, IOByteCount *len) override {
        if (!fEdidLen) return IONDRVFramebuffer::getDDCBlock(ci, block, type, opt, data, len);
        if (!data || !len || block < 1 || (int)(block * 128) > fEdidLen) return kIOReturnUnsupported;
        IOByteCount n = *len < 128 ? *len : 128; bcopy(fEdid + (block - 1) * 128, data, n); *len = n;
        return kIOReturnSuccess;
    }
    IOReturn getAttributeForConnection(IOIndex ci, IOSelect attr, uintptr_t *value) override {
        if (fEdidLen && attr == kConnectionSupportsHLDDCSense) return kIOReturnSuccess;
        // AppleBacklight passes a zeroed 128 byte block: lowest level at offset 8, highest at offset 16
        if (fBlPeriod && attr == XIFB_ATTR_BKLT && value) { value[1] = 0; value[2] = XIFB_BL_MAX; return kIOReturnSuccess; }
        IOReturn r = IONDRVFramebuffer::getAttributeForConnection(ci, attr, value);
        if (fBlPeriod && attr == kConnectionFlags && value) {
            if (r != kIOReturnSuccess) *value = 0;
            *value |= kIOConnectionBuiltIn;
            return kIOReturnSuccess;
        }
        return r;
    }
    IOReturn registerForInterruptType(IOSelect type, IOFBInterruptProc proc, OSObject *target, void *ref, void **iref) override {
        if (type == kIOFBVBLInterruptType && fTimingOk && fVblLock && proc && iref) {
            IOReturn r = kIOReturnNoResources;
            IOLockLock(fVblLock);
            for (auto &v : fVbl) {
                if (v.proc) continue;
                v.target = target; v.ref = ref; v.on = true;
                __atomic_store_n(&v.proc, proc, __ATOMIC_RELEASE);
                if (vblUpdate()) { *iref = &v; r = kIOReturnSuccess; }
                else { v.proc = nullptr; r = kIOReturnNotReady; }
                break;
            }
            IOLockUnlock(fVblLock);
            XIFBLOG("vblank interrupt registration: 0x%x", r);
            return r;
        }
        return IONDRVFramebuffer::registerForInterruptType(type, proc, target, ref, iref);
    }
    IOReturn unregisterInterrupt(void *iref) override {
        if (Vbl *v = vblSlot(iref)) {
            IOLockLock(fVblLock); v->on = false; v->proc = nullptr; vblUpdate(); IOLockUnlock(fVblLock);
            return kIOReturnSuccess;
        }
        return IONDRVFramebuffer::unregisterInterrupt(iref);
    }
    IOReturn setInterruptState(void *iref, UInt32 state) override {
        if (Vbl *v = vblSlot(iref)) {
            IOLockLock(fVblLock); v->on = state == kEnabledInterruptState; vblUpdate(); IOLockUnlock(fVblLock);
            return kIOReturnSuccess;
        }
        return IONDRVFramebuffer::setInterruptState(iref, state);
    }
    // IOGraphics computes the exact frame period from this; the boot NDRV has no timing to give
    IOReturn getTimingInfoForDisplayMode(IODisplayModeID mode, IOTimingInformation *info) override {
        IOReturn r = IONDRVFramebuffer::getTimingInfoForDisplayMode(mode, info);
        if (!info || !fTimingOk || (r == kIOReturnSuccess && (info->flags & kIODetailedTimingValid))) return r;
        if (r != kIOReturnSuccess) info->appleTimingID = kIOTimingIDInvalid;
        IODetailedTimingInformationV2 &d = info->detailedInfo.v2;
        bzero(&d, sizeof d);
        d.pixelClock = d.minPixelClock = d.maxPixelClock = fT[NVK5_T_PCLK];
        d.horizontalActive = fT[NVK5_T_HVIS]; d.horizontalBlanking = fT[NVK5_T_HTOT] - fT[NVK5_T_HVIS];
        d.horizontalSyncOffset = fT[NVK5_T_HSS] - fT[NVK5_T_HVIS]; d.horizontalSyncPulseWidth = fT[NVK5_T_HSE] - fT[NVK5_T_HSS];
        d.verticalActive = fT[NVK5_T_VVIS]; d.verticalBlanking = fT[NVK5_T_VTOT] - fT[NVK5_T_VVIS];
        d.verticalSyncOffset = fT[NVK5_T_VSS] - fT[NVK5_T_VVIS]; d.verticalSyncPulseWidth = fT[NVK5_T_VSE] - fT[NVK5_T_VSS];
        d.horizontalSyncConfig = fT[NVK5_T_HSYNCPOS] ? kIOSyncPositivePolarity : 0;
        d.verticalSyncConfig = fT[NVK5_T_VSYNCPOS] ? kIOSyncPositivePolarity : 0;
        info->flags = kIODetailedTimingValid;
        return kIOReturnSuccess;
    }
    IOReturn setAttributeForConnection(IOIndex ci, IOSelect attr, uintptr_t value) override {
        if (fBlPeriod && attr == XIFB_ATTR_BKLT) {
            const uint64_t level = value > XIFB_BL_MAX ? XIFB_BL_MAX : value;
            wr(XIFB_BL_DUTY, (uint32_t)(level * fBlPeriod / XIFB_BL_MAX));
            return kIOReturnSuccess;
        }
        return IONDRVFramebuffer::setAttributeForConnection(ci, attr, value);
    }
    IOReturn getAppleSense(IOIndex ci, UInt32 *sense, UInt32 *primary, UInt32 *extended, UInt32 *displayType) override {
        IOReturn r = IONDRVFramebuffer::getAppleSense(ci, sense, primary, extended, displayType);
        if (fBlPeriod && displayType && !primary && !extended) { *displayType = kPanelTFTConnect; return kIOReturnSuccess; }
        return r;
    }
    // the panel's size and refresh, and ValidForHiRes so the 2x sizes reach Displays settings (I-059 on NVRMFB)
    IOReturn getInformationForDisplayMode(IODisplayModeID mode, IODisplayModeInformation *info) override {
        IOReturn r = IONDRVFramebuffer::getInformationForDisplayMode(mode, info);
        if (r != kIOReturnSuccess || !info) return r;
        if (fHz16) info->refreshRate = fHz16;
        if (fEdidLen && fEdid[21] && fEdid[22]) { info->imageWidth = fEdid[21] * 10; info->imageHeight = fEdid[22] * 10; }
        info->flags |= kDisplayModeValidForHiResFlag;
        return r;
    }
};

OSDefineMetaClassAndStructors(XeGfxIntelFramebuffer, IONDRVFramebuffer)
