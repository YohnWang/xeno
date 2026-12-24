/*
 * Cortex-M (ARM EHABI) platform hooks for the generic stacktrace code.
 *
 * A recorded return address is stored as pc - 1 so addr2line maps it to the
 * call site inside the caller.  The bottom frame of a task (for example
 * FreeRTOS initializes LR to prvTaskExitError) is a function entry address
 * rather than a call return address, so pc - 1 lands just before that
 * function.  Detect that case through the .ARM.exidx table and keep the
 * entry address itself.
 */

#include "stacktrace_port.h"

extern "C"
{
extern const uint32_t __exidx_start[];
extern const uint32_t __exidx_end[];
}

static uintptr_t arm_exidx_selfrel31(const uint32_t *p)
{
    uint32_t off = *p;
    if(off & (1u << 30))
        off |= 0x80000000u;
    return reinterpret_cast<uintptr_t>(p) + static_cast<intptr_t>(static_cast<int32_t>(off));
}

/* Return true when pc is exactly the start address of an exidx function. */
static bool arm_is_function_start(uintptr_t pc)
{
    if(pc & 1)
        return false;

    const uint32_t *base = __exidx_start;
    size_t count = static_cast<size_t>(__exidx_end - __exidx_start) / 2;
    while(count > 0)
    {
        size_t half = count / 2;
        const uint32_t *mid = base + half * 2;
        uintptr_t start = arm_exidx_selfrel31(mid);
        if(start == pc)
            return true;
        if(start < pc)
        {
            base = mid + 2;
            count -= half + 1;
        }
        else
        {
            count = half;
        }
    }
    return false;
}

extern "C" uintptr_t stacktrace_frame_sp(struct _Unwind_Context *context) noexcept
{
    return static_cast<uintptr_t>(_Unwind_GetGR(context, 13));
}

extern "C" void stacktrace_fix_frames(stacktrace_array *parray) noexcept
{
    if(parray->n <= 0)
        return;
    uintptr_t pc = parray->a[parray->n - 1] + 1;
    if(pc != 0 && arm_is_function_start(pc))
        parray->a[parray->n - 1] = pc;
}
