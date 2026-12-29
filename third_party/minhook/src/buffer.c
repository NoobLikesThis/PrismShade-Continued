/*
 *  MinHook - The Minimalistic API Hooking Library for x64/x86
 *  Copyright (C) 2009-2017 Tsuda Kageyu.
 *  All rights reserved.
 *
 *  Redistribution and use in source and binary forms, with or without
 *  modification, are permitted provided that the following conditions
 *  are met:
 *
 *   1. Redistributions of source code must retain the above copyright
 *      notice, this list of conditions and the following disclaimer.
 *   2. Redistributions in binary form must reproduce the above copyright
 *      notice, this list of conditions and the following disclaimer in the
 *      documentation and/or other materials provided with the distribution.
 *
 *  THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 *  "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED
 *  TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A
 *  PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER
 *  OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 *  EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 *  PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 *  PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
 *  LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
 *  NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
 *  SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include <windows.h>
#include <string.h>
#include "buffer.h"

// Size of each memory block. (= page size of VirtualAlloc)
#define MEMORY_BLOCK_SIZE 0x1000

// Max range for seeking a memory block. (= 1024MB)
#define MAX_MEMORY_RANGE 0x40000000

// Memory protection flags to check the executable address.
#define PAGE_EXECUTE_FLAGS \
    (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)

// Memory slot.
typedef struct _MEMORY_SLOT
{
    union
    {
        struct _MEMORY_SLOT *pNext;
        UINT8 buffer[MEMORY_SLOT_SIZE];
    };
} MEMORY_SLOT, *PMEMORY_SLOT;

// Memory block info. Placed at the head of each block.
typedef struct _MEMORY_BLOCK
{
    struct _MEMORY_BLOCK *pNext;
    PMEMORY_SLOT pFree;         // First element of the free slot list.
    UINT usedCount;
} MEMORY_BLOCK, *PMEMORY_BLOCK;

//-------------------------------------------------------------------------
// Global Variables:
//-------------------------------------------------------------------------

// First element of the memory block list.
PMEMORY_BLOCK g_pMemoryBlocks;

//-------------------------------------------------------------------------
// Syscall-backed memory shim.
//
// A manually mapped runtime installs four raw NT stubs here.  Every memory
// primitive the hoo loader uses then issues its own syscall instead of entering
// an ntdll export, because the guarded target terminates the calling thread on
// the first ntdll call made from injected code (measured: a VirtualQuery never
// returned).  With no shim installed everything falls back to Win32.
//-------------------------------------------------------------------------
typedef LONG (NTAPI *PS_QUERY_FN)(HANDLE, VOID *, ULONG, VOID *, SIZE_T, SIZE_T *);
typedef LONG (NTAPI *PS_PROTECT_FN)(HANDLE, VOID **, SIZE_T *, ULONG, ULONG *);
typedef LONG (NTAPI *PS_ALLOC_FN)(HANDLE, VOID **, ULONG_PTR, SIZE_T *, ULONG, ULONG);
typedef LONG (NTAPI *PS_FREE_FN)(HANDLE, VOID **, SIZE_T *, ULONG);

#define PS_STUB_QUERY   0
#define PS_STUB_PROTECT 1
#define PS_STUB_ALLOC   2
#define PS_STUB_FREE    3
#define PS_HEAP_HEADER  16

static VOID *g_psStubs[4] = { NULL, NULL, NULL, NULL };

VOID PsInstallMemoryShim(VOID **stubs)
{
    UINT i;
    if (stubs == NULL)
        return;
    for (i = 0; i < 4; ++i)
        g_psStubs[i] = stubs[i];
}

BOOL PsShimInstalled(VOID)
{
    return g_psStubs[PS_STUB_ALLOC] != NULL;
}

LPVOID PsAlloc(LPVOID address, SIZE_T size, DWORD protect)
{
    if (g_psStubs[PS_STUB_ALLOC] == NULL)
        return VirtualAlloc(address, size, MEM_COMMIT | MEM_RESERVE, protect);
    {
        PS_ALLOC_FN fn = (PS_ALLOC_FN)g_psStubs[PS_STUB_ALLOC];
        PVOID base = address;
        SIZE_T region = size;
        if (fn(GetCurrentProcess(), &base, 0, &region, MEM_COMMIT | MEM_RESERVE, protect) < 0)
            return NULL;
        return base;
    }
}

BOOL PsFree(LPVOID address)
{
    if (address == NULL)
        return FALSE;
    if (g_psStubs[PS_STUB_FREE] == NULL)
        return VirtualFree(address, 0, MEM_RELEASE);
    {
        PS_FREE_FN fn = (PS_FREE_FN)g_psStubs[PS_STUB_FREE];
        PVOID base = address;
        SIZE_T region = 0;
        return fn(GetCurrentProcess(), &base, &region, MEM_RELEASE) >= 0;
    }
}

BOOL PsProtect(LPVOID address, SIZE_T size, DWORD protect, LPDWORD oldProtect)
{
    if (g_psStubs[PS_STUB_PROTECT] == NULL)
        return VirtualProtect(address, size, protect, oldProtect);
    {
        PS_PROTECT_FN fn = (PS_PROTECT_FN)g_psStubs[PS_STUB_PROTECT];
        PVOID base = address;
        SIZE_T region = size;
        ULONG previous = 0;
        const LONG status = fn(GetCurrentProcess(), &base, &region, protect, &previous);
        if (oldProtect != NULL)
            *oldProtect = previous;
        return status >= 0;
    }
}

SIZE_T PsQuery(LPVOID address, PMEMORY_BASIC_INFORMATION info, SIZE_T size)
{
    if (g_psStubs[PS_STUB_QUERY] == NULL)
        return VirtualQuery(address, info, size);
    {
        PS_QUERY_FN fn = (PS_QUERY_FN)g_psStubs[PS_STUB_QUERY];
        SIZE_T returned = 0;
        if (fn(GetCurrentProcess(), address, 0, info, size, &returned) < 0)
            return 0;
        return returned;
    }
}

VOID PsFlush(LPVOID address, SIZE_T size)
{
    if (g_psStubs[PS_STUB_QUERY] == NULL)
        FlushInstructionCache(GetCurrentProcess(), address, size);
    // With the shim installed the I-cache is left to the CPU: x64 keeps it
    // coherent and the flush itself would need an ntdll-adjacent call.
}

VOID *PsHeapAlloc(SIZE_T size)
{
    LPVOID block;
    if (size > 0x7FFFFFF0u)
        return NULL;
    block = PsAlloc(NULL, size + PS_HEAP_HEADER, PAGE_READWRITE);
    if (block == NULL)
        return NULL;
    *(SIZE_T *)block = size;
    memset((LPBYTE)block + PS_HEAP_HEADER, 0, size);
    return (LPBYTE)block + PS_HEAP_HEADER;
}

VOID *PsHeapRealloc(VOID *block, SIZE_T size)
{
    LPBYTE base;
    SIZE_T previous;
    VOID *next;
    if (block == NULL)
        return PsHeapAlloc(size);
    base = (LPBYTE)block - PS_HEAP_HEADER;
    previous = *(SIZE_T *)base;
    next = PsHeapAlloc(size);
    if (next == NULL)
        return NULL;
    memcpy(next, block, previous < size ? previous : size);
    PsFree(base);
    return next;
}

VOID PsHeapFree(VOID *block)
{
    if (block != NULL)
        PsFree((LPBYTE)block - PS_HEAP_HEADER);
}

// Route this translation unit's memory calls through the shim.  The shim
// functions above are defined first so they still reach the real Win32 APIs.
#define VirtualAlloc(a, s, t, p)       PsAlloc((a), (s), (p))
#define VirtualFree(a, s, t)           PsFree((a))
#define VirtualProtect(a, s, p, o)     PsProtect((a), (s), (p), (o))
#define VirtualQuery(a, i, s)          PsQuery((a), (i), (s))
#define FlushInstructionCache(h, a, s) PsFlush((a), (s))

//-------------------------------------------------------------------------
VOID InitializeBuffer(VOID)
{
    // Nothing to do for now.
}

//-------------------------------------------------------------------------
VOID UninitializeBuffer(VOID)
{
    PMEMORY_BLOCK pBlock = g_pMemoryBlocks;
    g_pMemoryBlocks = NULL;

    while (pBlock)
    {
        PMEMORY_BLOCK pNext = pBlock->pNext;
        VirtualFree(pBlock, 0, MEM_RELEASE);
        pBlock = pNext;
    }
}

//-------------------------------------------------------------------------
#if defined(_M_X64) || defined(__x86_64__)
static LPVOID FindPrevFreeRegion(LPVOID pAddress, LPVOID pMinAddr, DWORD dwAllocationGranularity)
{
    ULONG_PTR tryAddr = (ULONG_PTR)pAddress;

    // Round down to the allocation granularity.
    tryAddr -= tryAddr % dwAllocationGranularity;

    // Start from the previous allocation granularity multiply.
    tryAddr -= dwAllocationGranularity;

    while (tryAddr >= (ULONG_PTR)pMinAddr)
    {
        MEMORY_BASIC_INFORMATION mbi;
        if (VirtualQuery((LPVOID)tryAddr, &mbi, sizeof(mbi)) == 0)
            break;

        if (mbi.State == MEM_FREE)
            return (LPVOID)tryAddr;

        if ((ULONG_PTR)mbi.AllocationBase < dwAllocationGranularity)
            break;

        tryAddr = (ULONG_PTR)mbi.AllocationBase - dwAllocationGranularity;
    }

    return NULL;
}
#endif

//-------------------------------------------------------------------------
#if defined(_M_X64) || defined(__x86_64__)
static LPVOID FindNextFreeRegion(LPVOID pAddress, LPVOID pMaxAddr, DWORD dwAllocationGranularity)
{
    ULONG_PTR tryAddr = (ULONG_PTR)pAddress;

    // Round down to the allocation granularity.
    tryAddr -= tryAddr % dwAllocationGranularity;

    // Start from the next allocation granularity multiply.
    tryAddr += dwAllocationGranularity;

    while (tryAddr <= (ULONG_PTR)pMaxAddr)
    {
        MEMORY_BASIC_INFORMATION mbi;
        if (VirtualQuery((LPVOID)tryAddr, &mbi, sizeof(mbi)) == 0)
            break;

        if (mbi.State == MEM_FREE)
            return (LPVOID)tryAddr;

        tryAddr = (ULONG_PTR)mbi.BaseAddress + mbi.RegionSize;

        // Round up to the next allocation granularity.
        tryAddr += dwAllocationGranularity - 1;
        tryAddr -= tryAddr % dwAllocationGranularity;
    }

    return NULL;
}
#endif

//-------------------------------------------------------------------------
static PMEMORY_BLOCK GetMemoryBlock(LPVOID pOrigin)
{
    PMEMORY_BLOCK pBlock;
#if defined(_M_X64) || defined(__x86_64__)
    ULONG_PTR minAddr;
    ULONG_PTR maxAddr;

    // Fixed x64 user address-space limits and the invariant 64 KB allocation
    // granularity: the values are architectural, so no system query is needed.
    SYSTEM_INFO si;
    si.dwAllocationGranularity = 0x10000;
    minAddr = 0x10000;
    maxAddr = 0x00007FFFFFFEFFFFull;

    // pOrigin ± 512MB
    if ((ULONG_PTR)pOrigin > MAX_MEMORY_RANGE && minAddr < (ULONG_PTR)pOrigin - MAX_MEMORY_RANGE)
        minAddr = (ULONG_PTR)pOrigin - MAX_MEMORY_RANGE;

    if (maxAddr > (ULONG_PTR)pOrigin + MAX_MEMORY_RANGE)
        maxAddr = (ULONG_PTR)pOrigin + MAX_MEMORY_RANGE;

    // Make room for MEMORY_BLOCK_SIZE bytes.
    maxAddr -= MEMORY_BLOCK_SIZE - 1;
#endif

    // Look the registered blocks for a reachable one.
    for (pBlock = g_pMemoryBlocks; pBlock != NULL; pBlock = pBlock->pNext)
    {
#if defined(_M_X64) || defined(__x86_64__)
        // Ignore the blocks too far.
        if ((ULONG_PTR)pBlock < minAddr || (ULONG_PTR)pBlock >= maxAddr)
            continue;
#endif
        // The block has at least one unused slot.
        if (pBlock->pFree != NULL)
        {
            SetBufferProtection(pBlock, PAGE_READWRITE);
            return pBlock;
        }
    }

#if defined(_M_X64) || defined(__x86_64__)
    // Alloc a new block above if not found.
    {
        LPVOID pAlloc = pOrigin;
        while ((ULONG_PTR)pAlloc >= minAddr)
        {
            pAlloc = FindPrevFreeRegion(pAlloc, (LPVOID)minAddr, si.dwAllocationGranularity);
            if (pAlloc == NULL)
                break;

            pBlock = (PMEMORY_BLOCK)VirtualAlloc(
                pAlloc, MEMORY_BLOCK_SIZE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            if (pBlock != NULL)
                break;
        }
    }

    // Alloc a new block below if not found.
    if (pBlock == NULL)
    {
        LPVOID pAlloc = pOrigin;
        while ((ULONG_PTR)pAlloc <= maxAddr)
        {
            pAlloc = FindNextFreeRegion(pAlloc, (LPVOID)maxAddr, si.dwAllocationGranularity);
            if (pAlloc == NULL)
                break;

            pBlock = (PMEMORY_BLOCK)VirtualAlloc(
                pAlloc, MEMORY_BLOCK_SIZE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            if (pBlock != NULL)
                break;
        }
    }
#else
    // In x86 mode, a memory block can be placed anywhere.
    pBlock = (PMEMORY_BLOCK)VirtualAlloc(
        NULL, MEMORY_BLOCK_SIZE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
#endif

    if (pBlock != NULL)
    {
        // Build a linked list of all the slots.
        PMEMORY_SLOT pSlot = (PMEMORY_SLOT)pBlock + 1;
        pBlock->pFree = NULL;
        pBlock->usedCount = 0;
        do
        {
            pSlot->pNext = pBlock->pFree;
            pBlock->pFree = pSlot;
            pSlot++;
        } while ((ULONG_PTR)pSlot - (ULONG_PTR)pBlock <= MEMORY_BLOCK_SIZE - MEMORY_SLOT_SIZE);

        pBlock->pNext = g_pMemoryBlocks;
        g_pMemoryBlocks = pBlock;
    }

    return pBlock;
}

//-------------------------------------------------------------------------
VOID SetBufferProtection(LPVOID pBuffer, DWORD flProtect)
{
    ULONG_PTR blockBase = ((ULONG_PTR)pBuffer / MEMORY_BLOCK_SIZE) * MEMORY_BLOCK_SIZE;
    DWORD oldProtect;
    if (VirtualProtect((LPVOID)blockBase, MEMORY_BLOCK_SIZE, flProtect, &oldProtect))
    {
        if ((flProtect & PAGE_EXECUTE_FLAGS) != 0)
            FlushInstructionCache(GetCurrentProcess(), (LPVOID)blockBase, MEMORY_BLOCK_SIZE);
    }
}

//-------------------------------------------------------------------------
LPVOID AllocateBuffer(LPVOID pOrigin)
{
    PMEMORY_SLOT  pSlot;
    PMEMORY_BLOCK pBlock = GetMemoryBlock(pOrigin);
    if (pBlock == NULL)
        return NULL;

    // Remove an unused slot from the list.
    pSlot = pBlock->pFree;
    pBlock->pFree = pSlot->pNext;
    pBlock->usedCount++;
#ifdef _DEBUG
    // Fill the slot with INT3 for debugging.
    memset(pSlot, 0xCC, sizeof(MEMORY_SLOT));
#endif
    return pSlot;
}

//-------------------------------------------------------------------------
VOID FreeBuffer(LPVOID pBuffer)
{
    PMEMORY_BLOCK pBlock = g_pMemoryBlocks;
    PMEMORY_BLOCK pPrev = NULL;
    ULONG_PTR pTargetBlock = ((ULONG_PTR)pBuffer / MEMORY_BLOCK_SIZE) * MEMORY_BLOCK_SIZE;

    while (pBlock != NULL)
    {
        if ((ULONG_PTR)pBlock == pTargetBlock)
        {
            PMEMORY_SLOT pSlot = (PMEMORY_SLOT)pBuffer;
            SetBufferProtection(pBlock, PAGE_READWRITE);
#ifdef _DEBUG
            // Clear the released slot for debugging.
            memset(pSlot, 0x00, sizeof(MEMORY_SLOT));
#endif
            // Restore the released slot to the list.
            pSlot->pNext = pBlock->pFree;
            pBlock->pFree = pSlot;
            pBlock->usedCount--;

            // Free if unused.
            if (pBlock->usedCount == 0)
            {
                if (pPrev)
                    pPrev->pNext = pBlock->pNext;
                else
                    g_pMemoryBlocks = pBlock->pNext;

                VirtualFree(pBlock, 0, MEM_RELEASE);
            }

            break;
        }

        pPrev = pBlock;
        pBlock = pBlock->pNext;
    }
}

//-------------------------------------------------------------------------
BOOL IsExecutableAddress(LPVOID pAddress)
{
    MEMORY_BASIC_INFORMATION mi;
    VirtualQuery(pAddress, &mi, sizeof(mi));

    return (mi.State == MEM_COMMIT && (mi.Protect & PAGE_EXECUTE_FLAGS));
}
