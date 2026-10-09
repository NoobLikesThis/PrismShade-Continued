#include "../controller/MSControlState.h"

#include <cstdlib>
#include <iostream>

using namespace prismshade::windows;

static void require(bool value, const char *message)
{
   if (!value) { std::cerr << message << "\n"; std::exit(1); }
}

int main()
{
   ControlMessage request{};
   request.operation = ControlOperation::Register;
   request.target = {12, 900};
   request.renderer = {34, 901};
   auto packet = encode_control(request);
   ControlMessage decoded{};
   require(decode_control(packet, decoded) && decoded.renderer == request.renderer, "Identity round trip failed");
   packet[4] = 2;
   require(!decode_control(packet, decoded), "Unknown protocol version accepted");
   packet = encode_control(request);
   packet[71] = 1;
   require(!decode_control(packet, decoded), "Reserved bytes accepted");

   ControlState state;
   require(state.discover().stage == ControlStage::Waiting, "Empty controller not waiting");
   require(state.prepare(request.target), "Session preparation failed");
   state.ready(request.target);
   state.observe(request.target, true, 0);
   require(state.discover().target == request.target, "Sole visible session not selected");
   require(state.discover().renderer.pid == 0, "Capture preparation launched a renderer");
   require(state.register_renderer(request).stage == ControlStage::Connecting, "Manual renderer not registered");
   auto duplicate = request;
   duplicate.renderer = {35, 902};
   require(state.register_renderer(duplicate).renderer == request.renderer, "Duplicate replaced active renderer");
   request.operation = ControlOperation::Report;
   request.stage = ControlStage::Rendering;
   require((state.report(request).flags & ControlActivate) != 0, "Duplicate did not request activation");
   require(state.report(request).flags == 0, "Activation not consumed");
   auto reused = request;
   reused.target.creation++;
   require(state.report(reused).stage == ControlStage::Failed, "Reused target PID accepted");
   reused = request;
   reused.renderer.creation++;
   require(state.report(reused).stage == ControlStage::Failed, "Reused renderer PID accepted");
   state.detach(request.target, request.renderer);
   require(state.discover().stage == ControlStage::Ready, "Renderer exit stopped capture");
   require(state.register_renderer(duplicate).renderer == duplicate.renderer, "Renderer could not reopen");
   const ProcessIdentity other{13, 903};
   state.prepare(other);
   state.ready(other);
   state.observe(other, true, 0);
   require(state.discover().stage == ControlStage::Ambiguous, "Ambiguous visible sessions silently selected");
   state.observe(request.target, true, 10);
   state.observe(other, true, 20);
   require(state.discover().target == other, "Most recently focused visible session not selected");
   state.shutdown();
   duplicate.operation = ControlOperation::Report;
   require((state.report(duplicate).flags & ControlShutdown) != 0, "Controller shutdown not delivered");
   state.remove(other);
   require(state.discover().stage == ControlStage::Stopping, "Stopping controller accepted discovery");
   std::cout << "Control protocol, manual startup, activation, restart, identity and shutdown passed\n";
}
