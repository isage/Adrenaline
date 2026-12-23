/*
    Adrenaline
    Copyright (C) 2026, Adrenaline contributors

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/

/*
 * A record of the crash that stopped the PSP side (debug builds only).
 *
 * An exception no module handles ends in sceExceptionManager's default
 * handler: an endless loop, still in exception state, so with interrupts
 * off.  The PSP side is dead from then on.  Thirty seconds later the Vita
 * host misses its heartbeat, which the vblank interrupt keeps, and closes
 * with a fatal error (C1-2858-3).  Nothing tells what crashed, or where.
 *
 * The handler installed here keeps the registers instead and puts the
 * thread that crashed to sleep.  Everything else carries on, and a thread
 * of its own writes the registers to the log.
 */

// #ifdef DEBUG

#include <stddef.h>
#include <string.h>

#include <pspkernel.h>
#include <psploadcore.h>
#include <pspsdk.h>

#include <systemctrl.h>

#include <adrenaline_log.h>

#include "modulepatches.h"

#define EXCEPTION_MODULE "sceExceptionManager"
#define EXCEPTION_LIBRARY "ExceptionManagerForKernel"

#define NID_REGISTER_DEFAULT 0x0A998599

#define REPORT_PRIORITY 0x10
#define REPORT_STACK_SIZE 0x2000
#define REPORT_POLL_USEC (200 * 1000)

#define STACK_WORDS 48
#define USER_MEMORY_START 0x08800000
#define USER_MEMORY_END 0x0C000000

enum {
    REG_SP = 29,
    REG_RA = 31,
};

/* Filled in by CrashHandlerStub, which knows these offsets */
typedef struct {
    u32 busy;
    u32 epc;
    u32 cause;
    u32 bad_address;
    u32 status;
    u32 gpr[32];
} CrashContext;

// _Static_assert(offsetof(CrashContext, epc)         == 4,  "CrashHandlerStub expects epc here");
// _Static_assert(offsetof(CrashContext, cause)       == 8,  "CrashHandlerStub expects cause here");
// _Static_assert(offsetof(CrashContext, bad_address) == 12, "CrashHandlerStub expects bad_address
// here"); _Static_assert(offsetof(CrashContext, status)      == 16, "CrashHandlerStub expects
// status here"); _Static_assert(offsetof(CrashContext, gpr)         == 20, "CrashHandlerStub
// expects gpr here");

extern u32 CrashHandlerStub[];

CrashContext g_crash;

static SceUID g_crashed_thread = -1;

static const char *const g_exception_names[] = {
    "Interrupt",
    "TLB modification",
    "TLB load miss",
    "TLB store miss",
    "Address error (load)",
    "Address error (store)",
    "Bus error (code)",
    "Bus error (data)",
    "Syscall",
    "Breakpoint",
    "Reserved instruction",
    "Coprocessor unusable",
    "Overflow",
    "Trap",
};

static const char *const g_reg_names[32] = {
    "zr", "at", "v0", "v1", "a0", "a1", "a2", "a3", "t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7",
    "s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7", "t8", "t9", "k0", "k1", "gp", "sp", "fp", "ra",
};

/*
 * Where the exception returns to: the thread that crashed, in kernel mode
 * and still on its own stack.  It never goes back to what it was doing.
 */
void CrashPark(void) {
    g_crashed_thread = sceKernelGetThreadId();

    for (;;) {
        sceKernelSleepThread();
    }
}

/* Log an address of code as its module and the offset into it. */
static void ReportCodeAddress(const char *what, u32 address) {
    SceModule *mod = sceKernelFindModuleByAddress(address);

    if (mod != NULL) {
        logmsg(
            "[CRASH]: %s 0x%08lX: %s + 0x%lX\n", what, address, mod->modname,
            address - mod->text_addr
        );
    } else {
        logmsg("[CRASH]: %s 0x%08lX: no module\n", what, address);
    }
}

static void ReportStack(u32 sp) {
    if (sp < USER_MEMORY_START || sp >= USER_MEMORY_END - 4 * STACK_WORDS || (sp & 3) != 0) {
        return;
    }

    const u32 *stack = (const u32 *)sp;

    for (int i = 0; i < STACK_WORDS; i += 4) {
        logmsg(
            "[CRASH]: sp+0x%02X  0x%08lX 0x%08lX 0x%08lX 0x%08lX\n", 4 * i, stack[i], stack[i + 1],
            stack[i + 2], stack[i + 3]
        );
    }
}

static void Report(void) {
    const CrashContext *c = &g_crash;

    u32 code = (c->cause >> 2) & 0x1F,
        names = sizeof(g_exception_names) / sizeof(g_exception_names[0]);

    SceKernelThreadInfo info;

    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);

    if (g_crashed_thread < 0 || sceKernelReferThreadStatus(g_crashed_thread, &info) < 0) {
        strcpy(info.name, "?");
    }

    logmsg(
        "[CRASH]: %s in thread %s, address 0x%08lX\n",
        (code < names) ? g_exception_names[code] : "exception", info.name, c->bad_address
    );
    logmsg("[CRASH]: cause 0x%08lX, status 0x%08lX\n", c->cause, c->status);

    ReportCodeAddress("pc", c->epc);
    ReportCodeAddress("ra", c->gpr[REG_RA]);

    for (int i = 0; i < 32; i += 4) {
        logmsg(
            "[CRASH]: %s 0x%08lX  %s 0x%08lX  %s 0x%08lX  %s 0x%08lX\n", g_reg_names[i], c->gpr[i],
            g_reg_names[i + 1], c->gpr[i + 1], g_reg_names[i + 2], c->gpr[i + 2],
            g_reg_names[i + 3], c->gpr[i + 3]
        );
    }

    ReportStack(c->gpr[REG_SP]);
}

/* Waits for the crashed thread to be parked, then writes the report once. */
static int CrashReportThread(SceSize args, void *argp) {
    while (g_crashed_thread < 0) {
        sceKernelDelayThread(REPORT_POLL_USEC);
    }

    Report();

    return sceKernelExitDeleteThread(0);
}

void CrashReportInstall(void) {
    int (*register_default)(void *stub) =
        (void *)sctrlHENFindFunction(EXCEPTION_MODULE, EXCEPTION_LIBRARY, NID_REGISTER_DEFAULT);

    if (register_default == NULL) {
        logmsg("[ERROR]: %s: %s not found\n", __func__, EXCEPTION_LIBRARY);
        return;
    }

    SceUID thid = sceKernelCreateThread(
        "CrashReport", CrashReportThread, REPORT_PRIORITY, REPORT_STACK_SIZE, 0, NULL
    );

    if (thid < 0) {
        logmsg("[ERROR]: %s: no report thread: 0x%08X\n", __func__, thid);
        return;
    }

    int res = register_default(CrashHandlerStub);

    if (res < 0) {
        logmsg("[ERROR]: %s: handler refused: 0x%08X\n", __func__, res);
        sceKernelDeleteThread(thid);
        return;
    }

    sceKernelStartThread(thid, 0, NULL);
    logmsg2("[INFO]: Crash Reporter set up successfully\n");
}

// #endif
