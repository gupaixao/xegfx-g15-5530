/* <wtl> project: xegfx | phase timers of i915 execbuf, read through debug.xegfx_eb </wtl> */
#ifndef XG_EBTIME_H
#define XG_EBTIME_H
/* 0-6: setup, engine, lookup_vmas, relocate_parse, request_create, submit_add, release;
 * 7-11, inside relocate_parse: pin_engine (throttle), lock_vmas, vma_pin, reserve_fences, eb_reserve
 * 12-23, inside i915_vma_pin_ww when it has to bind: get_pages, rpm_get, lock_vm, vma_work, pt_stash_alloc,
 * pt_stash_map, vm_mutex, insert, bind, commit, unlock, end */
#define XG_EB_PHASES 24
#ifndef __cplusplus
#include <linux/types.h>
void xg_eb_mark(int phase, u64 *t);
#endif
#endif
