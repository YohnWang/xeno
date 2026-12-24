#pragma once

#include <stdint.h>
#include <stacktrace.h>
#include <unwind.h>

/* Platform hooks for the generic print_stacktrace.cc implementation. */

#ifdef __cplusplus
extern "C"
{
#endif

/* Stack pointer of the current unwind frame, used to filter repeated frames. */
uintptr_t stacktrace_frame_sp(struct _Unwind_Context *context) noexcept;

/* Fix up platform-specific frame addresses after unwinding finishes. */
void stacktrace_fix_frames(stacktrace_array *parray) noexcept;

#ifdef __cplusplus
}
#endif
