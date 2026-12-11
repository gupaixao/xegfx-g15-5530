// SPDX-License-Identifier: MIT
/*
 * Pipe A's vertical blank interrupt, for XeGfxIntelFB. i915 runs without its display code here (the panel keeps the
 * firmware's mode), so nothing else owns the display interrupt registers: this file enables the one source macOS
 * needs and acknowledges it from i915's own handler. Without it the desktop ran at IOGraphics' 30 Hz fallback.
 */
#include "i915_drv.h"
#include "i915_reg.h"
#include "intel_uncore.h"
#include "xg_vblank.h"

static void __iomem *xg_vbl_regs;
static void (*xg_vbl_fn)(void *);
static void *xg_vbl_arg;

void
xg_vblank_attach(void __iomem *regs)
{
	WRITE_ONCE(xg_vbl_regs, regs);
}

/* from gen11_irq_handler, with the master interrupt disabled: acknowledge, then tell the framebuffer */
void
xg_vblank_irq(void __iomem *regs)
{
	void (*fn)(void *);
	u32 iir;

	raw_reg_write(regs, GEN11_DISPLAY_INT_CTL, 0);
	iir = raw_reg_read(regs, GEN8_DE_PIPE_IIR(PIPE_A));
	if (iir)
		raw_reg_write(regs, GEN8_DE_PIPE_IIR(PIPE_A), iir);
	raw_reg_write(regs, GEN11_DISPLAY_INT_CTL, GEN11_DISPLAY_IRQ_ENABLE);

	fn = smp_load_acquire(&xg_vbl_fn);
	if ((iir & GEN8_PIPE_VBLANK) && fn != NULL)
		fn(xg_vbl_arg);
}

/* fn is called at each vblank while on; -ENODEV until i915 has installed its interrupt handler */
int
xg_vblank_set(void (*fn)(void *), void *arg, int on)
{
	void __iomem *regs = READ_ONCE(xg_vbl_regs);

	if (regs == NULL)
		return (-ENODEV);
	if (fn != NULL) {
		xg_vbl_arg = arg;
		smp_store_release(&xg_vbl_fn, fn);
	}
	if (on) {
		raw_reg_write(regs, GEN8_DE_PIPE_IIR(PIPE_A), GEN8_PIPE_VBLANK);
		raw_reg_write(regs, GEN8_DE_PIPE_IER(PIPE_A), GEN8_PIPE_VBLANK);
		raw_reg_write(regs, GEN8_DE_PIPE_IMR(PIPE_A), ~GEN8_PIPE_VBLANK);
		raw_reg_write(regs, GEN11_DISPLAY_INT_CTL, GEN11_DISPLAY_IRQ_ENABLE);
	} else {
		raw_reg_write(regs, GEN8_DE_PIPE_IMR(PIPE_A), ~0u);
	}
	return (0);
}
