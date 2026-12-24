#include"stacktrace.h"
#include"stacktrace_port.h"
#include<unwind.h>
#include<stdint.h>
#include<unistd.h>
#include<string.h>
#include<stdlib.h>

#include<iterator>

[[gnu::weak]] const char *__programname = "main";

/* Default platform hooks; a platform port can provide strong overrides. */
extern "C"
{
[[gnu::weak]] uintptr_t stacktrace_frame_sp(struct _Unwind_Context *context) noexcept
{
    (void)context;
    return 0;
}

[[gnu::weak]] void stacktrace_fix_frames(stacktrace_array *parray) noexcept
{
    (void)parray;
}
}

struct backtrace_context
{
    stacktrace_array *parray;
    uintptr_t last_pc;
    uintptr_t last_sp;
};

static _Unwind_Reason_Code backtrace_callback(struct _Unwind_Context* context, void* arg)
{
    uintptr_t pc = _Unwind_GetIP(context);
    if (pc == 0)
        return _URC_END_OF_STACK;

    auto *ctx = static_cast<backtrace_context *>(arg);
    stacktrace_array *parray = ctx->parray;
    if(parray->n >= (int)std::size(parray->a))
        return _URC_END_OF_STACK;

    // 入口汇编（如 Reset_Handler）没有可恢复的 LR，EHABI 可能在同一帧上循环：
    // 此时 PC 和 SP 都不会变化。递归调用会出现相同 PC，但 SP 逐层不同。
    uintptr_t sp = stacktrace_frame_sp(context);
    if(pc == ctx->last_pc && sp == ctx->last_sp)
        return _URC_END_OF_STACK;
    ctx->last_pc = pc;
    ctx->last_sp = sp;

    parray->a[parray->n] = pc - 1;
    parray->n++;

    return _URC_NO_REASON;
}

void store_current_stacktrace(stacktrace_array *parray)
{
    parray->n = 0;
    backtrace_context ctx{parray, 0, 0};
    _Unwind_Backtrace(backtrace_callback, &ctx);
    stacktrace_fix_frames(parray);
}

static void write_terminal(const char *s)
{
    __write_terminal(s);
}

void print_stacktrace_array(const stacktrace_array *parray)
{
    write_terminal("addr2line -i -p -C -f -e ");
    write_terminal(__programname);
    write_terminal(" ");
    for(int i = 0; i < parray->n; i++)
    {
        char buf[8 * 2 + 1] = {};
        std::to_chars(std::begin(buf), std::end(buf), parray->a[i], 16);
        write_terminal("0x");
        write_terminal(buf);
        write_terminal(" ");
    }
    write_terminal("\r\n");
}

void print_stacktrace()
{
    stacktrace_array array;
    store_current_stacktrace(&array);
    print_stacktrace_array(&array);
}
