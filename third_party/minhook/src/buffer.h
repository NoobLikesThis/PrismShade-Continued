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

#pragma once

// Size of each memory slot.
#if defined(_M_X64) || defined(__x86_64__)
    #define MEMORY_SLOT_SIZE 64
#else
    #define MEMORY_SLOT_SIZE 32
#endif

VOID   InitializeBuffer(VOID);
VOID   UninitializeBuffer(VOID);
// Syscall-backed memory primitives.  A manually mapped runtime installs these
// so hook installation never enters a guarded ntdll export: the target kills the
// calling thread on the first such call.  Everything falls back to Win32 when no
// shim is installed, so normal hosts and the self-tests are unaffected.
VOID   PsInstallMemoryShim(VOID **stubs);   // [0]=query [1]=protect [2]=alloc [3]=free
BOOL   PsShimInstalled(VOID);
LPVOID PsAlloc(LPVOID address, SIZE_T size, DWORD protect);
BOOL   PsFree(LPVOID address);
BOOL   PsProtect(LPVOID address, SIZE_T size, DWORD protect, LPDWORD oldProtect);
SIZE_T PsQuery(LPVOID address, PMEMORY_BASIC_INFORMATION info, SIZE_T size);
VOID   PsFlush(LPVOID address, SIZE_T size);
VOID  *PsHeapAlloc(SIZE_T size);
VOID  *PsHeapRealloc(VOID *block, SIZE_T size);
VOID   PsHeapFree(VOID *block);

LPVOID AllocateBuffer(LPVOID pOrigin);
VOID   SetBufferProtection(LPVOID pBuffer, DWORD flProtect);
VOID   FreeBuffer(LPVOID pBuffer);
BOOL   IsExecutableAddress(LPVOID pAddress);
