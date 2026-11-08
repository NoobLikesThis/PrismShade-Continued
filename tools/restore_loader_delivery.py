import io

P = 'windows/loaders/MSWindowsInjector.cpp'
s = io.open(P, encoding='utf-8', newline='').read()
NL = chr(92) + 'n'
CR = chr(13) + chr(10)


def crjoin(lines):
    return CR.join(lines)


# 1. restore the original (broad) handle mask: the legacy delivery needs it.
new_mask = crjoin([
    '   // Query rights only.  The mapper opens its own short-lived handle with the',
    '   // narrow injection mask, so this process never holds a VM/thread-capable',
    '   // handle to the target and nothing in the table is worth flagging.',
    '   Handle process(OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_QUERY_LIMITED_INFORMATION',
    '      | SYNCHRONIZE, FALSE, target));',
]) + CR
old_mask = crjoin([
    '   Handle process(OpenProcess(PROCESS_CREATE_THREAD | PROCESS_DUP_HANDLE | PROCESS_QUERY_INFORMATION',
    '      | PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ | SYNCHRONIZE, FALSE, target));',
]) + CR
if new_mask in s:
    s = s.replace(new_mask, old_mask)

# 2. restore the legacy delivery tail.
start = s.index('   // Local validation: the export table')
end = s.index('#ifndef PRISMSHADE_CONTROLLER')
tail = crjoin([
    '   // Local loading resolves the exported entry RVA; DllMain performs no capture work.',
    '   std::puts("LOAD stage=local-export-validation begin");',
    '   HMODULE local = LoadLibraryExW(path.c_str(), nullptr,',
    '      LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);',
    '   if (!local) return failure("LoadLibraryExW (local DLL validation)");',
    '   const auto entry = GetProcAddress(local, start ? "prism_runtime_start" : "prism_runtime_stop");',
    '   if (!entry) {',
    '      FreeLibrary(local);',
    '      return failure("runtime export lookup");',
    '   }',
    '   const std::uintptr_t entryOffset = reinterpret_cast<std::uintptr_t>(entry) - reinterpret_cast<std::uintptr_t>(local);',
    '   DWORD lookupError = ERROR_SUCCESS;',
    '   unsigned snapshotRetries = 0;',
    '   std::uintptr_t remote = module_base(target, path.wstring(), true, lookupError, snapshotRetries);',
    '   std::printf("LOAD stage=initial-module-lookup found=%u error=%lu snapshot-retries=%uNL",',
    '      remote != 0 ? 1U : 0U, lookupError, snapshotRetries);',
    '   const bool inspectionFailed = remote == 0 && lookupError != ERROR_MOD_NOT_FOUND;',
    '   if (inspectionFailed) {',
    '      FreeLibrary(local);',
    '      std::fprintf(stderr, "Target module inspection failed: Windows error %lu; runtime entry was not invoked.NL", lookupError);',
    '      target_status(process.get(), "initial-module-lookup-failed");',
    '      return 1;',
    '   }',
    '   if (start && remote == 0) {',
    '      const FARPROC load = GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW");',
    '      HMODULE owner = nullptr;',
    '      if (!load || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS',
    '         | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(load), &owner)) {',
    '         FreeLibrary(local);',
    '         return failure("LoadLibraryW owner lookup");',
    '      }',
    '      wchar_t ownerPath[MAX_PATH]{};',
    '      GetModuleFileNameW(owner, ownerPath, MAX_PATH);',
    '      DWORD ownerError = ERROR_SUCCESS;',
    '      const auto ownerRemote = module_base(target, std::filesystem::path(ownerPath).filename().wstring(), false, ownerError, snapshotRetries);',
    '      std::printf("LOAD stage=loader-module-lookup found=%u error=%lu snapshot-retries=%uNL",',
    '         ownerRemote != 0 ? 1U : 0U, ownerError, snapshotRetries);',
    '      if (ownerRemote == 0) {',
    '         FreeLibrary(local);',
    '         std::fprintf(stderr, "Windows loader module was not observed in the target: lookup error %lu.NL", ownerError);',
    '         target_status(process.get(), "loader-module-lookup-failed");',
    '         return 1;',
    '      }',
    '      const std::uintptr_t loadRemote = ownerRemote + reinterpret_cast<std::uintptr_t>(load)',
    '         - reinterpret_cast<std::uintptr_t>(owner);',
    '      const std::wstring name = path.wstring();',
    '      const SIZE_T bytes = (name.size() + 1) * sizeof(wchar_t);',
    '      void *storage = VirtualAllocEx(process.get(), nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);',
    '      SIZE_T wrote = 0;',
    '      bool finished = true;',
    '      DWORD loaded = 0;',
    '      bool called = storage && WriteProcessMemory(process.get(), storage, name.c_str(), bytes, &wrote) && wrote == bytes;',
    '      if (called) {',
    '         std::puts("LOAD stage=remote-library begin");',
    '         called = remote_call(process.get(), loadRemote, storage, loaded, finished);',
    '         const DWORD callError = GetLastError();',
    '         std::printf("LOAD stage=remote-library result=%u finished=%u thread-code=%lu (0x%08lx)NL", called ? 1U : 0U, finished ? 1U : 0U, loaded, loaded);',
    '         SetLastError(callError);',
    '      }',
    '      const DWORD error = GetLastError();',
    '      if (storage && finished) VirtualFreeEx(process.get(), storage, 0, MEM_RELEASE);',
    '      if (!called) {',
    '         FreeLibrary(local);',
    '         SetLastError(error);',
    '         target_status(process.get(), "remote-library-failed");',
    '         return failure("remote LoadLibraryW");',
    '      }',
    '      remote = module_base(target, name, true, lookupError, snapshotRetries);',
    '      std::printf("LOAD stage=loaded-module-lookup found=%u error=%lu snapshot-retries=%uNL",',
    '         remote != 0 ? 1U : 0U, lookupError, snapshotRetries);',
    '   }',
    '   FreeLibrary(local);',
    '   if (remote == 0) {',
    '      std::fprintf(stderr, "Runtime DLL was not observed: module lookup error %lu; runtime entry was not invoked.NL", lookupError);',
    '      target_status(process.get(), "loaded-module-lookup-failed");',
    '      return 1;',
    '   }',
    '   DWORD result = 0;',
    '   bool finished = true;',
    '   std::printf("LOAD stage=runtime-entry action=%s beginNL", start ? "start" : "stop");',
    '   if (!remote_call(process.get(), remote + entryOffset, nullptr, result, finished)) {',
    '      target_status(process.get(), "runtime-entry-failed");',
    '      return failure("runtime entry");',
    '   }',
    '   std::printf("LOAD stage=runtime-entry result=%lu (0x%08lx)NL", result, result);',
    '   if (result != ERROR_SUCCESS) {',
    '      std::fprintf(stderr, "Runtime entry returned Windows error %luNL", result);',
    '      return 1;',
    '   }',
    '   std::printf("Runtime %s confirmed: pid=%lu DLL=%lsNL", start ? "start" : "stop", target, path.c_str());',
    '   return 0;',
    '}',
    '',
    '',
    '',
]).replace('NL', NL)
s = s[:start] + tail + s[end:]

# 3. restore the helpers the legacy path calls.
asserts = crjoin([
    'static_assert(SnapshotErrorBadLength == static_cast<std::uint32_t>(ERROR_BAD_LENGTH));',
    'static_assert(SnapshotErrorPartialCopy == static_cast<std::uint32_t>(ERROR_PARTIAL_COPY));',
]) + CR + CR

module_base = crjoin([
    'static std::uintptr_t module_base(DWORD process, const std::wstring &name, bool exactPath, DWORD &error, unsigned &retries)',
    '{',
    '   retries = 0;',
    '   for (;;) {',
    '      error = ERROR_SUCCESS;',
    '      Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, process));',
    '      if (snapshot) {',
    '         MODULEENTRY32W entry{};',
    '         entry.dwSize = sizeof(entry);',
    '         if (Module32FirstW(snapshot.get(), &entry)) {',
    '            do {',
    '               const wchar_t *observed = exactPath ? entry.szExePath : entry.szModule;',
    '               if (_wcsicmp(observed, name.c_str()) == 0) return reinterpret_cast<std::uintptr_t>(entry.modBaseAddr);',
    '            } while (Module32NextW(snapshot.get(), &entry));',
    '         }',
    '         error = GetLastError();',
    '         if (error == ERROR_NO_MORE_FILES) error = ERROR_MOD_NOT_FOUND;',
    '      } else {',
    '         error = GetLastError();',
    '      }',
    '      if (!retry_module_snapshot(error, retries)) return 0;',
    '      ++retries;',
    '      Sleep(SnapshotRetryDelayMilliseconds);',
    '   }',
    '}',
    '',
    '',
]) + CR

remote_call = crjoin([
    'static bool remote_call(HANDLE process, std::uintptr_t address, void *argument, DWORD &result, bool &finished)',
    '{',
    '   LPTHREAD_START_ROUTINE routine = nullptr;',
    '   static_assert(sizeof(routine) == sizeof(address));',
    '   std::memcpy(&routine, &address, sizeof(routine));',
    '   Handle thread(CreateRemoteThread(process, nullptr, 0, routine, argument, 0, nullptr));',
    '   if (!thread) return false;',
    '   const DWORD waited = WaitForSingleObject(thread.get(), 15000);',
    '   finished = waited == WAIT_OBJECT_0;',
    '   if (!finished) {',
    '      if (waited != WAIT_FAILED) SetLastError(waited == WAIT_TIMEOUT ? WAIT_TIMEOUT : ERROR_GEN_FAILURE);',
    '      return false;',
    '   }',
    '   return GetExitCodeThread(thread.get(), &result) != FALSE;',
    '}',
    '',
    '',
]) + CR

anchor = 'static void target_status(HANDLE process'
s = s.replace(anchor, asserts + module_base + anchor, 1)
anchor3 = 'static int failure(const char *operation)'
s = s.replace(anchor3, remote_call + anchor3, 1)

io.open(P, 'w', encoding='utf-8', newline='').write(s)
odd = [i + 1 for i, line in enumerate(s.split(CR)) if line.count('"') % 2]
print('odd-quote lines:', odd)
print('has CreateRemoteThread:', 'CreateRemoteThread(process' in s)
print('has manual_map_pid:', 'manual_map_pid' in s)
