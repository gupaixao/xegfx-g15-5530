// SPDX-License-Identifier: MIT
/*
 * XeGfx compute stress on the render engine: XG_CTXS contexts, each running a batch of XG_WALKERS GPGPU_WALKERs, a
 * MEDIA_STATE_FLUSH and a stalling PIPE_CONTROL with a post-sync write after every walker (the boundary where Apple's
 * driver hangs on this GPU). The CPU checks every byte the walkers wrote, so a pass means the EUs really ran.
 * Needs stages 1-6.
 *
 * EU kernel and state layout from IGT lib/gpgpu_fill.c and lib/gpu_cmds.c (gen12_gpgpu_fillfunc),
 * Copyright (c) 2015, 2018 Intel Corporation, MIT.
 */
#include <linux/pci.h>
#include <linux/string.h>
#include <linux/ktime.h>

#include "i915_drv.h"
#include "i915_request.h"
#include "i915_vma.h"
#include "gem/i915_gem_internal.h"
#include "gem/i915_gem_object.h"
#include "gt/intel_context.h"
#include "gt/intel_engine.h"
#include "gt/intel_gpu_commands.h"
#include "gt/intel_ring.h"
#include "gt/intel_gt.h"

#include "xg_i915.h"

#define XG_CTXS		4
#define XG_WALKERS	32
#define XG_SIDE		1024u			/* destination: 1024 x 1024 bytes, R8, linear */
#define XG_DATA		(XG_SIDE * XG_SIDE)
#define XG_DST_SIZE	(XG_DATA + 4096)	/* the extra page takes the post-sync writes */
#define XG_BB_SIZE	8192
#define XG_VFE_THREADS	63			/* maximum threads - 1; the 16 EU part has 112 */

/* state offsets inside the batch object, which is also the surface, dynamic and instruction base */
#define XG_CURBE	4096
#define XG_BT		4160
#define XG_SS		4224
#define XG_KERNEL	4288
#define XG_IDD		4480

#define XG_GFXPIPE(p, o, s)	((3u << 29) | ((u32)(p) << 27) | ((u32)(o) << 24) | ((u32)(s) << 16))

static const u32 xg_gen12_fill_kernel[][4] = {
	{ 0x00020061, 0x01050000, 0x00000104, 0x00000000 },
	{ 0x00000069, 0x02058220, 0x02000024, 0x00000004 },
	{ 0x00000061, 0x02250220, 0x000000c4, 0x00000000 },
	{ 0x00030061, 0x04050220, 0x00460005, 0x00000000 },
	{ 0x00010261, 0x04050220, 0x00220205, 0x00000000 },
	{ 0x00000061, 0x04454220, 0x00000000, 0x0000000f },
	{ 0x00040661, 0x05050220, 0x00000104, 0x00000000 },
	{ 0x00049031, 0x00000000, 0xc0000414, 0x02a00000 },
	{ 0x00030061, 0x70050220, 0x00460005, 0x00000000 },
	{ 0x00040131, 0x00000004, 0x7020700c, 0x10000000 },
};

struct xg_slot {
	struct intel_context *ce;
	struct drm_i915_gem_object *bb_obj, *dst_obj;
	struct i915_vma *bb, *dst;
	u32 *bb_map;
	u8 *dst_map;
	struct i915_request *rq;
	u8 color;
};

static struct xg_slot xg_slots[XG_CTXS];
static int xg_ready, xg_broken;

static int
xg_obj(struct drm_i915_private *i915, struct i915_address_space *vm, u32 size, struct drm_i915_gem_object **obj,
    struct i915_vma **vma, void **map)
{
	int err;

	*obj = i915_gem_object_create_internal(i915, size);
	if (IS_ERR(*obj))
		return (PTR_ERR(*obj));
	*vma = i915_vma_instance(*obj, vm, NULL);
	if (IS_ERR(*vma))
		return (PTR_ERR(*vma));
	if ((err = i915_vma_pin(*vma, 0, 0, PIN_USER)) != 0)
		return (err);
	*map = i915_gem_object_pin_map_unlocked(*obj, I915_MAP_WB);
	return (IS_ERR(*map) ? PTR_ERR(*map) : 0);
}

static void
xg_build_batch(struct xg_slot *s)
{
	u64 bb = i915_vma_offset(s->bb), dst = i915_vma_offset(s->dst), post = dst + XG_DATA;
	u32 *b = s->bb_map, *cs = b, *p;
	int i;

	memset(b, 0, XG_BB_SIZE);

	b[XG_BT / 4] = XG_SS;
	p = b + XG_SS / 4;
	p[0] = (1u << 29) | (0x140u << 18) | (1u << 16) | (1u << 14) | (1u << 8);	/* 2D, R8_UNORM, align 4, RW */
	p[2] = ((XG_SIDE - 1) << 16) | (XG_SIDE - 1);
	p[3] = XG_SIDE - 1;								/* pitch */
	p[7] = (4u << 25) | (5u << 22) | (6u << 19) | (7u << 16);			/* channels r g b a */
	p[8] = lower_32_bits(dst);
	p[9] = upper_32_bits(dst);
	memcpy(b + XG_KERNEL / 4, xg_gen12_fill_kernel, sizeof(xg_gen12_fill_kernel));
	p = b + XG_IDD / 4;
	p[0] = XG_KERNEL;
	p[2] = 1u << 18;	/* single program flow */
	p[4] = XG_BT;
	p[5] = 1u << 16;	/* one GRF of constant data */
	p[6] = 1;		/* one thread per group */

	*cs++ = XG_GFXPIPE(1, 1, 4) | (3u << 8) | 2;	/* PIPELINE_SELECT GPGPU */

	*cs++ = XG_GFXPIPE(0, 1, 1) | (19 - 2);		/* STATE_BASE_ADDRESS */
	*cs++ = 1; *cs++ = 0;				/* general */
	*cs++ = 1;					/* stateless data port */
	*cs++ = lower_32_bits(bb) | 1; *cs++ = upper_32_bits(bb);	/* surface */
	*cs++ = lower_32_bits(bb) | 1; *cs++ = upper_32_bits(bb);	/* dynamic */
	*cs++ = 0; *cs++ = 0;						/* indirect */
	*cs++ = lower_32_bits(bb) | 1; *cs++ = upper_32_bits(bb);	/* instruction */
	*cs++ = 0xfffff000 | 1;
	*cs++ = XG_BB_SIZE | 1;
	*cs++ = 0xfffff000 | 1;
	*cs++ = XG_BB_SIZE | 1;
	*cs++ = 1; *cs++ = 0; *cs++ = 0xfffff000;	/* bindless */

	*cs++ = XG_GFXPIPE(2, 0, 0) | (9 - 2);		/* MEDIA_VFE_STATE */
	*cs++ = 0; *cs++ = 0;
	*cs++ = (XG_VFE_THREADS << 16) | (1 << 8);	/* threads, URB entries */
	*cs++ = 0;
	*cs++ = 1;					/* CURBE size */
	*cs++ = 0; *cs++ = 0; *cs++ = 0;

	*cs++ = XG_GFXPIPE(2, 0, 1) | (4 - 2);		/* MEDIA_CURBE_LOAD */
	*cs++ = 0; *cs++ = 64; *cs++ = XG_CURBE;

	*cs++ = XG_GFXPIPE(2, 0, 2) | (4 - 2);		/* MEDIA_INTERFACE_DESCRIPTOR_LOAD */
	*cs++ = 0; *cs++ = 32; *cs++ = XG_IDD;

	for (i = 0; i < XG_WALKERS; i++) {
		*cs++ = XG_GFXPIPE(2, 1, 5) | 13;	/* GPGPU_WALKER */
		*cs++ = 0; *cs++ = 0; *cs++ = 0;
		*cs++ = 1u << 30;			/* SIMD16, one thread per group */
		*cs++ = 0; *cs++ = 0; *cs++ = XG_SIDE / 16;
		*cs++ = 0; *cs++ = 0; *cs++ = XG_SIDE;
		*cs++ = 0; *cs++ = 1;
		*cs++ = 0xffff;
		*cs++ = 0xffffffff;
		*cs++ = XG_GFXPIPE(2, 0, 4);		/* MEDIA_STATE_FLUSH */
		*cs++ = 0;
		*cs++ = GFX_OP_PIPE_CONTROL(6) | PIPE_CONTROL0_HDC_PIPELINE_FLUSH;
		*cs++ = PIPE_CONTROL_CS_STALL | PIPE_CONTROL_DC_FLUSH_ENABLE | PIPE_CONTROL_QW_WRITE;
		*cs++ = lower_32_bits(post);
		*cs++ = upper_32_bits(post);
		*cs++ = i + 1;
		*cs++ = 0;
	}
	*cs++ = MI_BATCH_BUFFER_END;
	*cs++ = MI_NOOP;
}

static int
xg_stress_setup(struct drm_i915_private *i915, struct intel_engine_cs *engine)
{
	int i, err;

	for (i = 0; i < XG_CTXS; i++) {
		struct xg_slot *s = &xg_slots[i];

		s->ce = intel_context_create(engine);
		if (IS_ERR(s->ce))
			return (PTR_ERR(s->ce));
		if ((err = xg_obj(i915, s->ce->vm, XG_BB_SIZE, &s->bb_obj, &s->bb, (void **)&s->bb_map)) != 0)
			return (err);
		if ((err = xg_obj(i915, s->ce->vm, XG_DST_SIZE, &s->dst_obj, &s->dst, (void **)&s->dst_map)) != 0)
			return (err);
		xg_build_batch(s);
	}
	return (0);
}

static int
xg_use(struct i915_request *rq, struct i915_vma *vma, bool write)
{
	int err;

	i915_vma_lock(vma);
	err = i915_request_await_object(rq, vma->obj, write);
	if (err == 0)
		err = i915_vma_move_to_active(vma, rq, write ? EXEC_OBJECT_WRITE : 0);
	i915_vma_unlock(vma);
	return (err);
}

static int
xg_submit(struct xg_slot *s, u8 color)
{
	struct intel_engine_cs *engine = s->ce->engine;
	struct i915_request *rq;
	int err;

	s->color = color;
	s->bb_map[XG_CURBE / 4] = color;
	drm_clflush_virt_range(s->bb_map, XG_BB_SIZE);
	memset(s->dst_map, (u8)~color, XG_DATA);
	memset(s->dst_map + XG_DATA, 0, 8);
	drm_clflush_virt_range(s->dst_map, XG_DST_SIZE);
	intel_gt_chipset_flush(engine->gt);

	/* not i915_request_create: it needs a context already pinned, ce->timeline is NULL until then */
	rq = intel_context_create_request(s->ce);
	if (IS_ERR(rq))
		return (PTR_ERR(rq));
	err = xg_use(rq, s->bb, false);
	if (err == 0)
		err = xg_use(rq, s->dst, true);
	if (err == 0 && engine->emit_init_breadcrumb)
		err = engine->emit_init_breadcrumb(rq);
	if (err == 0)
		err = engine->emit_flush(rq, EMIT_INVALIDATE);
	if (err == 0)
		err = engine->emit_bb_start(rq, i915_vma_offset(s->bb), XG_BB_SIZE, 0);
	if (err == 0)
		err = engine->emit_flush(rq, EMIT_FLUSH);
	if (err)
		i915_request_set_error_once(rq, err);
	i915_request_get(rq);
	i915_request_add(rq);
	s->rq = rq;
	return (err);
}

/* wait for the slot's request, then check everything the GPU should have written */
static int
xg_collect(struct xg_slot *s, struct xg_i915_stress *st)
{
	u64 want = 0x0101010101010101ull * s->color;
	const u64 *q = (const u64 *)s->dst_map;
	long t;
	u32 i, bad = 0;

	t = i915_request_wait(s->rq, 0, msecs_to_jiffies(10000));
	st->fence_error = t < 0 ? 0 : s->rq->fence.error;
	i915_request_put(s->rq);
	s->rq = NULL;
	drm_clflush_virt_range(s->dst_map, XG_DST_SIZE);
	st->postsync = *(const u32 *)(s->dst_map + XG_DATA);
	for (i = 0; i < XG_DATA / 8; i++)
		if (q[i] != want)
			bad++;
	st->bad_qwords = bad;
	if (t < 0)
		return ((int)t);		/* -ETIME: the GPU did not finish */
	if (st->fence_error)
		return (st->fence_error);	/* reset took the request */
	if (bad || st->postsync != XG_WALKERS)
		return (-EILSEQ);		/* finished, wrong result */
	return (0);
}

int
xg_i915_stress(struct xg_i915_stress *st, int seconds)
{
	struct intel_engine_cs *engine, *rcs = NULL;
	struct drm_i915_private *i915;
	struct pci_dev *pdev = NULL;
	unsigned int resets0, engine0;
	ktime_t t0;
	u32 round = 0;
	int i, err = 0;

	memset(st, 0, sizeof(*st));
	while ((pdev = lkpi_pci_get_device(PCI_VENDOR_ID_INTEL, PCI_ANY_ID, pdev)) != NULL)
		if (pdev_to_i915(pdev) != NULL)
			break;
	if (pdev == NULL)
		return (-ENODEV);
	i915 = pdev_to_i915(pdev);
	for_each_uabi_engine(engine, i915)
		if (engine->class == RENDER_CLASS) {
			rcs = engine;
			break;
		}
	if (rcs == NULL || GRAPHICS_VER(i915) != 12) {
		err = -ENODEV;
		goto out;
	}
	if (xg_broken) {
		err = -EIO;
		goto out;
	}
	if (!xg_ready) {
		if ((err = xg_stress_setup(i915, rcs)) != 0) {
			xg_broken = 1;
			goto out;
		}
		xg_ready = 1;
	}
	resets0 = i915_reset_count(&i915->gpu_error);
	engine0 = i915_reset_engine_count(&i915->gpu_error, rcs);
	t0 = ktime_get();
	do {
		for (i = 0; i < XG_CTXS; i++) {
			int e = xg_submit(&xg_slots[i], (u8)(1 + round * XG_CTXS + i));

			if (e && !err)
				err = e;
		}
		/* collect all of them even after a failure; keep the first failure's details */
		for (i = 0; i < XG_CTXS; i++) {
			struct xg_i915_stress one = *st;
			int e;

			if (xg_slots[i].rq == NULL)
				continue;
			e = xg_collect(&xg_slots[i], &one);
			if (e == 0)
				st->batches++;
			if (!err) {
				st->fence_error = one.fence_error;
				st->bad_qwords = one.bad_qwords;
				st->postsync = one.postsync;
				if (e) {
					err = e;
					st->failed_slot = i;
				}
			}
		}
		round++;
		st->ms = ktime_ms_delta(ktime_get(), t0);
	} while (!err && st->ms < seconds * 1000ll);
	st->resets = i915_reset_count(&i915->gpu_error) - resets0;
	st->engine_resets = i915_reset_engine_count(&i915->gpu_error, rcs) - engine0;
	st->walkers = st->batches * XG_WALKERS;
	if (!err && (st->resets || st->engine_resets))
		err = -EIO;
	if (err)
		xg_broken = 1;	/* a failed run leaves the GPU state unknown; a fresh boot starts over */
out:
	pci_dev_put(pdev);
	return (err);
}
