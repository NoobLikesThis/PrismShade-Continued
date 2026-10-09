#pragma once

#include "MSControlState.h"
#include "../transport/MSWindowsPipe.h"

#include <filesystem>

namespace prismshade::windows {

ProcessIdentity process_identity(HANDLE process);
bool matching_process(ProcessIdentity identity);
bool same_account(HANDLE process);
bool process_image_matches(HANDLE process, const std::filesystem::path &image);
std::wstring control_pipe_name();
Handle create_control_pipe();
bool control_exchange(const ControlMessage &request, ControlMessage &response,
   const std::filesystem::path &kit, HANDLE stop = nullptr);
bool control_request(HANDLE pipe, ControlMessage &request, const std::filesystem::path &renderer, HANDLE stop);
bool control_reply(HANDLE pipe, ControlMessage response, HANDLE stop);

}
