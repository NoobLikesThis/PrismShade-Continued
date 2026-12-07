#include "MSControlPipe.h"

#include <sddl.h>
#include <vector>

namespace prismshade::windows {

static std::vector<unsigned char> token_user(HANDLE process)
{
   HANDLE raw = nullptr;
   if (!OpenProcessToken(process, TOKEN_QUERY, &raw)) return {};
   Handle token(raw);
   DWORD size = 0;
   GetTokenInformation(token.get(), TokenUser, nullptr, 0, &size);
   if (size == 0 || size > 65536) return {};
   std::vector<unsigned char> data(size);
   if (!GetTokenInformation(token.get(), TokenUser, data.data(), size, &size)) return {};
   return data;
}

ProcessIdentity process_identity(HANDLE process)
{
   FILETIME created{}, exited{}, kernel{}, user{};
   ProcessIdentity identity{};
   if (GetProcessTimes(process, &created, &exited, &kernel, &user)) {
      identity.pid = GetProcessId(process);
      std::memcpy(&identity.creation, &created, sizeof(identity.creation));
   }
   return identity;
}

bool matching_process(ProcessIdentity identity)
{
   Handle process(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, identity.pid));
   return process && process_identity(process.get()) == identity && WaitForSingleObject(process.get(), 0) == WAIT_TIMEOUT;
}

bool same_account(HANDLE process)
{
   auto ours = token_user(GetCurrentProcess());
   auto theirs = token_user(process);
   if (ours.empty() || theirs.empty()) return false;
   DWORD oursSession = 0, theirsSession = 0;
   if (!ProcessIdToSessionId(GetCurrentProcessId(), &oursSession)
      || !ProcessIdToSessionId(GetProcessId(process), &theirsSession) || oursSession != theirsSession) return false;
   return EqualSid(reinterpret_cast<TOKEN_USER *>(ours.data())->User.Sid,
      reinterpret_cast<TOKEN_USER *>(theirs.data())->User.Sid) != FALSE;
}

bool process_image_matches(HANDLE process, const std::filesystem::path &image)
{
   wchar_t path[32768]{};
   DWORD size = 32768;
   if (!QueryFullProcessImageNameW(process, 0, path, &size)) return false;
   std::error_code error;
   if (std::filesystem::equivalent(path, image, error) && !error) return true;
   // Hosted from the launcher's payload, both peers run from the launcher's
   // image rather than the kit's exes: accept that image too.
   wchar_t own[32768]{};
   const DWORD ownSize = 32768;
   if (GetModuleFileNameW(nullptr, own, ownSize) == 0) return false;
   error.clear();
   return std::filesystem::equivalent(path, own, error) && !error;
}

std::wstring control_pipe_name()
{
   auto data = token_user(GetCurrentProcess());
   if (data.empty()) return {};
   wchar_t *sid = nullptr;
   if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER *>(data.data())->User.Sid, &sid)) return {};
   DWORD session = 0;
   const bool valid = ProcessIdToSessionId(GetCurrentProcessId(), &session) != FALSE;
   const auto name = valid ? L"\\\\.\\pipe\\PrismShadeControl-v1-" + std::wstring(sid) + L"-" + std::to_wstring(session) : L"";
   LocalFree(sid);
   return name;
}

Handle create_control_pipe()
{
   const auto name = control_pipe_name();
   auto data = token_user(GetCurrentProcess());
   if (name.empty() || data.empty()) return Handle{};
   wchar_t *sid = nullptr;
   if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER *>(data.data())->User.Sid, &sid)) return Handle{};
   const std::wstring descriptor = L"D:P(A;;GA;;;" + std::wstring(sid) + L")";
   LocalFree(sid);
   PSECURITY_DESCRIPTOR security = nullptr;
   if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(descriptor.c_str(), SDDL_REVISION_1, &security, nullptr)) return Handle{};
   SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), security, FALSE};
   Handle pipe(CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
      PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
      1, 4096, 4096, 1000, &attributes));
   LocalFree(security);
   return pipe;
}

bool control_exchange(const ControlMessage &request, ControlMessage &response,
   const std::filesystem::path &kit, HANDLE stop)
{
   const auto name = control_pipe_name();
   if (name.empty()) return false;
   Handle pipe(CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
      OPEN_EXISTING, FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr));
   if (!pipe && GetLastError() == ERROR_PIPE_BUSY) {
      WaitNamedPipeW(name.c_str(), 200);
      pipe.reset(CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
         OPEN_EXISTING, FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr));
   }
   if (!pipe) return false;
   ULONG pid = 0;
   if (!GetNamedPipeServerProcessId(pipe.get(), &pid)) return false;
   Handle server(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
   if (!server || !same_account(server.get()) || !process_image_matches(server.get(), kit / L"injector.exe")) {
      SetLastError(ERROR_ACCESS_DENIED);
      return false;
   }
   auto packet = encode_control(request);
   const DWORD size = static_cast<DWORD>(packet.size());
   if (!pipe_transfer(pipe.get(), packet.data(), size, true, stop, 1000)
      || !pipe_transfer(pipe.get(), packet.data(), size, false, stop, 1000)) return false;
   const bool valid = decode_control(packet, response) && response.operation == request.operation
      && response.controller == process_identity(server.get());
   if (!valid) SetLastError(ERROR_INVALID_DATA);
   if (valid) {
      unsigned char acknowledged = 1;
      if (!pipe_transfer(pipe.get(), &acknowledged, 1, true, stop, 200)) return false;
   }
   return valid;
}

bool control_request(HANDLE pipe, ControlMessage &request, const std::filesystem::path &renderer, HANDLE stop)
{
   ControlPacket packet{};
   const bool transferred = pipe_transfer(pipe, packet.data(),
      static_cast<DWORD>(packet.size()), false, stop, 1000);
   const DWORD transferError = transferred ? 0 : GetLastError();
   const bool decoded = transferred && decode_control(packet, request);
   if (!transferred || !decoded) {
      std::fprintf(stderr, "CONTROL request rejected transfer=%u error=%lu decode=%u\n",
         transferred ? 1U : 0U, transferError, decoded ? 1U : 0U);
      SetLastError(ERROR_INVALID_DATA);
      return false;
   }
   ULONG pid = 0;
   if (!GetNamedPipeClientProcessId(pipe, &pid)) return false;
   Handle client(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
   const bool identity = client && same_account(client.get()) && process_identity(client.get()) == request.renderer;
   if (!identity || !process_image_matches(client.get(), renderer)) { SetLastError(ERROR_ACCESS_DENIED); return false; }
   return true;
}

bool control_reply(HANDLE pipe, ControlMessage response, HANDLE stop)
{
   response.controller = process_identity(GetCurrentProcess());
   auto packet = encode_control(response);
   return pipe_transfer(pipe, packet.data(), static_cast<DWORD>(packet.size()), true, stop, 1000);
}

}
