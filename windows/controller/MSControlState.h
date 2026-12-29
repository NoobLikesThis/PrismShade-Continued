#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

namespace prismshade::windows {

struct ProcessIdentity {
   std::uint32_t pid = 0;
   std::uint64_t creation = 0;
   bool operator==(const ProcessIdentity &other) const { return pid == other.pid && creation == other.creation; }
};

enum class ControlOperation : std::uint32_t { Discover = 1, Register, Report, Activate };
enum class ControlStage : std::uint32_t {
   Waiting, Preparing, Ready, Connecting, WaitingColor, WaitingDepth, Inactive, Rendering, Failed, Stopping, Ambiguous, FocusDenied
};
inline constexpr std::uint32_t ControlActivate = 1;
inline constexpr std::uint32_t ControlShutdown = 2;
// The session captures the target's window and takes depth from the external
// host instead of the hook runtime; without it the session is the hook path.
inline constexpr std::uint32_t ControlWindowCapture = 4;
inline constexpr std::uint32_t ControlKnownFlags = ControlActivate | ControlShutdown | ControlWindowCapture;
inline constexpr std::uint32_t ControlIdentityError = 1168;

struct ControlMessage {
   ControlOperation operation = ControlOperation::Discover;
   ControlStage stage = ControlStage::Waiting;
   std::uint32_t error = 0;
   std::uint32_t flags = 0;
   ProcessIdentity target{};
   ProcessIdentity renderer{};
   ProcessIdentity controller{};
};

using ControlPacket = std::array<std::uint8_t, 72>;

inline ControlPacket encode_control(const ControlMessage &message)
{
   ControlPacket packet{};
   packet[0] = 'P'; packet[1] = 'S'; packet[2] = 'C'; packet[3] = '1';
   packet[4] = 1;
   packet[6] = static_cast<std::uint8_t>(packet.size());
   const auto put = [&packet](std::size_t offset, std::uint64_t value, std::size_t length) {
      for (std::size_t i = 0; i < length; ++i) packet[offset + i] = static_cast<std::uint8_t>(value >> (i * 8));
   };
   put(8, static_cast<std::uint32_t>(message.operation), 4);
   put(12, static_cast<std::uint32_t>(message.stage), 4);
   put(16, message.error, 4); put(20, message.flags, 4);
   put(24, message.target.pid, 4); put(28, message.renderer.pid, 4);
   put(32, message.target.creation, 8); put(40, message.renderer.creation, 8);
   put(48, message.controller.pid, 4); put(56, message.controller.creation, 8);
   return packet;
}

inline bool decode_control(const ControlPacket &packet, ControlMessage &message)
{
   const bool header = packet[0] == 'P' && packet[1] == 'S' && packet[2] == 'C' && packet[3] == '1'
      && packet[4] == 1 && packet[5] == 0 && packet[6] == packet.size() && packet[7] == 0;
   if (!header) return false;
   for (std::size_t i = 52; i < 56; ++i) if (packet[i] != 0) return false;
   for (std::size_t i = 64; i < packet.size(); ++i) if (packet[i] != 0) return false;
   const auto get = [&packet](std::size_t offset, std::size_t length) {
      std::uint64_t value = 0;
      for (std::size_t i = 0; i < length; ++i) value |= static_cast<std::uint64_t>(packet[offset + i]) << (i * 8);
      return value;
   };
   const auto operation = get(8, 4);
   const auto stage = get(12, 4);
   const auto flags = get(20, 4);
   if (operation < 1 || operation > 4 || stage > static_cast<std::uint32_t>(ControlStage::FocusDenied) || flags > ControlKnownFlags) return false;
   message = {static_cast<ControlOperation>(operation), static_cast<ControlStage>(stage),
      static_cast<std::uint32_t>(get(16, 4)), static_cast<std::uint32_t>(flags),
      {static_cast<std::uint32_t>(get(24, 4)), get(32, 8)},
      {static_cast<std::uint32_t>(get(28, 4)), get(40, 8)},
      {static_cast<std::uint32_t>(get(48, 4)), get(56, 8)}};
   return true;
}

inline const char *control_stage_name(ControlStage stage)
{
   switch (stage) {
      case ControlStage::Waiting: return "Waiting for Roblox";
      case ControlStage::Preparing: return "Preparing capture";
      case ControlStage::Ready: return "Open the overlay executable";
      case ControlStage::Connecting: return "Connecting";
      case ControlStage::WaitingColor: return "Waiting for fresh color";
      case ControlStage::WaitingDepth: return "Bypass: depth unavailable or stale";
      case ControlStage::Inactive: return "Hidden: game inactive or minimized";
      case ControlStage::Rendering: return "Rendering";
      case ControlStage::Failed: return "Failed";
      case ControlStage::Stopping: return "Stopping";
      case ControlStage::Ambiguous: return "Focus the intended Roblox window";
      case ControlStage::FocusDenied: return "Focus request denied: SetForegroundWindow returned 0; click Roblox once";
   }
   return "Unknown state";
}

class ControlState {
public:
   struct Session {
      ControlMessage message{};
      bool visible = false;
      std::uint64_t focused = 0;
   };
   bool prepare(ProcessIdentity target) {
      if (sessions_.size() >= 16 || find(target)) return false;
      Session session;
      session.message.target = target;
      session.message.stage = ControlStage::Preparing;
      sessions_.push_back(session);
      return true;
   }
   void ready(ProcessIdentity target, bool windowCapture = false) {
      if (auto *session = find(target)) {
         session->message.stage = ControlStage::Ready;
         if (windowCapture) session->message.flags |= ControlWindowCapture;
      }
   }
   void fail(ProcessIdentity target, std::uint32_t error) {
      if (auto *session = find(target)) { session->message.stage = ControlStage::Failed; session->message.error = error; }
   }
   void observe(ProcessIdentity target, bool visible, std::uint64_t focused) {
      if (auto *session = find(target)) { session->visible = visible; if (focused) session->focused = focused; }
   }
   ControlMessage discover() const {
      if (stopping_) { ControlMessage result; result.stage = ControlStage::Stopping; return result; }
      const Session *selected = nullptr;
      std::size_t visible = 0;
      for (const auto &session : sessions_) {
         if (!session.visible) continue;
         ++visible;
         if (!selected || session.focused > selected->focused) selected = &session;
      }
      ControlMessage result;
      if (!selected) return result;
      if (visible > 1 && selected->focused == 0) { result.stage = ControlStage::Ambiguous; return result; }
      return selected->message;
   }
   ControlMessage register_renderer(const ControlMessage &request) {
      auto *session = find(request.target);
      if (!session || stopping_ || request.renderer.pid == 0 || request.renderer.creation == 0) return rejected(request);
      auto &message = session->message;
      if (message.renderer.pid != 0) {
         if (!(message.renderer == request.renderer)) message.flags |= ControlActivate;
      } else if (message.stage == ControlStage::Ready) {
         message.renderer = request.renderer;
         message.stage = ControlStage::Connecting;
         message.error = 0;
      }
      return message;
   }
   ControlMessage report(const ControlMessage &request) {
      auto *session = find(request.target);
      if (!session || !(session->message.renderer == request.renderer)) return rejected(request);
      auto &message = session->message;
      message.stage = stopping_ ? ControlStage::Stopping : request.stage;
      message.error = request.error;
      auto result = message;
      message.flags &= ~ControlActivate;
      return result;
   }
   void detach(ProcessIdentity target, ProcessIdentity renderer) {
      if (auto *session = find(target); session && session->message.renderer == renderer) {
         session->message.renderer = {};
         session->message.stage = stopping_ ? ControlStage::Stopping : ControlStage::Ready;
         session->message.flags &= ControlWindowCapture;
         session->message.error = 0;
      }
   }
   void remove(ProcessIdentity target) {
      sessions_.erase(std::remove_if(sessions_.begin(), sessions_.end(), [target](const Session &session) {
         return session.message.target == target;
      }), sessions_.end());
   }
   void shutdown() {
      stopping_ = true;
      for (auto &session : sessions_) session.message.flags |= ControlShutdown;
   }
   const std::vector<Session> &sessions() const { return sessions_; }

private:
   Session *find(ProcessIdentity target) {
      for (auto &session : sessions_) if (session.message.target == target) return &session;
      return nullptr;
   }
   static ControlMessage rejected(const ControlMessage &request) {
      auto result = request;
      result.stage = ControlStage::Failed;
      result.error = ControlIdentityError;
      return result;
   }
   std::vector<Session> sessions_;
   bool stopping_ = false;
};

}
