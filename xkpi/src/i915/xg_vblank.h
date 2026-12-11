/* SPDX-License-Identifier: MIT */
#ifndef XG_VBLANK_H
#define XG_VBLANK_H
void xg_vblank_attach(void __iomem *regs);
void xg_vblank_irq(void __iomem *regs);
int xg_vblank_set(void (*fn)(void *), void *arg, int on);
#endif
