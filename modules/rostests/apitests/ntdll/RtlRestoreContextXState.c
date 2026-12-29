/*
 * PROJECT:     LiberNT API tests
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     Tests that RtlRestoreContext restores the extended state of the context
 */

#include "precomp.h"
#include <immintrin.h>

/* Offset of the AVX component in the standard XSAVE layout */
#define AVX_STATE_OFFSET 576
#define YMM_COUNT 16

typedef struct _TEST_CONTEXT_CHUNK
{
    LONG Offset;
    ULONG Length;
} TEST_CONTEXT_CHUNK;

typedef struct _TEST_CONTEXT_EX
{
    TEST_CONTEXT_CHUNK All;
    TEST_CONTEXT_CHUNK Legacy;
    TEST_CONTEXT_CHUNK XState;
} TEST_CONTEXT_EX;

static DECLSPEC_ALIGN(64) UCHAR SaveArea[AVX_STATE_OFFSET + YMM_COUNT * sizeof(M128A)];
static volatile LONG ContinueCalls;

#ifdef __GNUC__
__attribute__((target("xsave")))
#endif
static DECLSPEC_NOINLINE VOID
SaveAvxState(VOID)
{
    _xsave64(SaveArea, XSTATE_MASK_AVX);
}

/* Returns TRUE when the context was resumed and FALSE when RtlRestoreContext returned */
static DECLSPEC_NOINLINE BOOLEAN
RestoreContext(
    _Inout_ PCONTEXT Context,
    _In_ ULONG ContextFlags)
{
    volatile LONG Pass = 0;

    RtlCaptureContext(Context);
    if (InterlockedIncrement(&Pass) == 1)
    {
        Context->ContextFlags = ContextFlags;
        RtlRestoreContext(Context, NULL);
        return FALSE;
    }

    SaveAvxState();
    return TRUE;
}

static VOID
CheckRestore(
    _Inout_ PCONTEXT Context,
    _Out_writes_(YMM_COUNT) PM128A Upper,
    _In_ ULONG ContextFlags)
{
    PM128A Restored = (PM128A)(SaveArea + AVX_STATE_OFFSET);
    ULONG i;

    /* The flags make the values of each call different */
    for (i = 0; i < YMM_COUNT; i++)
    {
        Upper[i].Low = 0xA500000000000000ULL + ((ULONG64)ContextFlags << 8) + i;
        Upper[i].High = 0x5A00000000000000LL + ((ULONG64)ContextFlags << 8) + i;
    }

    RtlZeroMemory(SaveArea, sizeof(SaveArea));
    ok(RestoreContext(Context, ContextFlags), "%lx: RtlRestoreContext returned\n", ContextFlags);
    for (i = 0; i < YMM_COUNT; i++)
    {
        ok(Restored[i].Low == Upper[i].Low && Restored[i].High == Upper[i].High,
           "%lx: ymm%lu: upper half is %I64x %I64x\n", ContextFlags, i, Restored[i].High, Restored[i].Low);
    }
}

static NTSTATUS
NTAPI
FailContinue(
    _In_ PCONTEXT Context,
    _In_ BOOLEAN TestAlert)
{
    InterlockedIncrement(&ContinueCalls);
    return STATUS_INSUFFICIENT_RESOURCES;
}

/* A valid context must not be resumed without its extended state when NtContinue fails */
static VOID
CheckFailedContinue(
    _Inout_ PCONTEXT Context)
{
    /* mov rax, FailContinue; jmp rax */
    UCHAR Jump[12] = { 0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xE0 };
    UCHAR Original[sizeof(Jump)];
    PVOID Continue = GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtContinue");
    PVOID Target = FailContinue;
    DWORD Protection;
    BOOLEAN Resumed;

    if (!Continue || !VirtualProtect(Continue, sizeof(Jump), PAGE_EXECUTE_READWRITE, &Protection))
    {
        ok(FALSE, "Could not make NtContinue writable: %lu\n", GetLastError());
        return;
    }

    RtlCopyMemory(&Jump[2], &Target, sizeof(Target));
    RtlCopyMemory(Original, Continue, sizeof(Original));
    RtlCopyMemory(Continue, Jump, sizeof(Jump));
    FlushInstructionCache(GetCurrentProcess(), Continue, sizeof(Jump));

    Resumed = RestoreContext(Context, CONTEXT_FULL | CONTEXT_XSTATE);

    RtlCopyMemory(Continue, Original, sizeof(Original));
    FlushInstructionCache(GetCurrentProcess(), Continue, sizeof(Original));
    VirtualProtect(Continue, sizeof(Original), Protection, &Protection);

    ok_long(ContinueCalls, 1);
    ok(!Resumed, "The context was resumed without its extended state\n");
}

START_TEST(RtlRestoreContextXState)
{
    PCONTEXT Context;
    TEST_CONTEXT_EX *ContextEx;
    PVOID Buffer;
    PM128A Upper;
    DWORD Length = 0;

    if (!(GetEnabledXStateFeatures() & XSTATE_MASK_AVX))
    {
        skip("AVX is not enabled\n");
        return;
    }

    InitializeContext2(NULL, CONTEXT_FULL | CONTEXT_XSTATE, NULL, &Length, XSTATE_MASK_AVX);
    Buffer = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, Length);
    ok(Buffer != NULL, "Could not allocate %lu bytes\n", Length);
    if (!Buffer)
        return;

    if (!InitializeContext2(Buffer, CONTEXT_FULL | CONTEXT_XSTATE, &Context, &Length, XSTATE_MASK_AVX) ||
        !SetXStateFeaturesMask(Context, XSTATE_MASK_AVX))
    {
        ok(FALSE, "Could not set up the context: %lu\n", GetLastError());
        goto Cleanup;
    }

    Length = 0;
    Upper = LocateXStateFeature(Context, XSTATE_AVX, &Length);
    ok(Upper != NULL, "No AVX state in the context\n");
    ok_long(Length, YMM_COUNT * sizeof(M128A));
    if (!Upper || Length != YMM_COUNT * sizeof(M128A))
        goto Cleanup;

    CheckRestore(Context, Upper, CONTEXT_FULL | CONTEXT_XSTATE);
    CheckRestore(Context, Upper, CONTEXT_CONTROL | CONTEXT_INTEGER | CONTEXT_XSTATE);
    CheckFailedContinue(Context);

    /* Nothing is restored when the extended state is not usable */
    ContextEx = (TEST_CONTEXT_EX *)(Context + 1);
    ContextEx->XState.Length = 0;
    ok(!RestoreContext(Context, CONTEXT_FULL | CONTEXT_XSTATE), "The context was resumed\n");

Cleanup:
    HeapFree(GetProcessHeap(), 0, Buffer);
}
