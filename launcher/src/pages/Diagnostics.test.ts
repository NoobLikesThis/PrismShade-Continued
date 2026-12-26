import { describe, expect, it } from "vitest";

import { parseInjectorLine, parseOverlayLine, parseOverlayLines, topError } from "./Diagnostics";

describe("overlay crash diagnostics", () => {
   it("keeps the screenshot's execute fault together with its exception", () => {
      const lines = [
         "FOCUS SetForegroundWindow returned=1 target=42008",
         "CRASH exception=0xc0000005 address=00007ff623a30000",
         "CRASH detail=execute target_address=00007ff623a30000",
      ];
      const parsed = parseOverlayLines(lines);

      expect(parsed).toHaveLength(2);
      expect(topError(parsed)).toBe("CRASH: access violation (0xC0000005) at 00007ff623a30000 (execute of 00007ff623a30000)");
      expect(parsed[1].raw).toContain("\nCRASH detail=");
   });

   it("preserves an exception while the detail line has not arrived", () => {
      expect(topError(parseOverlayLines(["CRASH exception=0xC0000005 address=1234"])))
         .toBe("CRASH: access violation (0xC0000005) at 1234");
   });

   it("distinguishes illegal and privileged instructions", () => {
      expect(parseOverlayLine("CRASH exception=0xc000001d").text).toContain("illegal instruction");
      expect(parseOverlayLine("CRASH exception=0xc0000096").text).toContain("privileged instruction");
   });

   it("preserves the crash module and relative offset across ASLR", () => {
      const parsed = parseOverlayLines([
         "CRASH exception=0xc0000005 address=00007ffc0a526e66 module=dxgi.dll offset=0x2e6e66",
         "CRASH detail=write target_address=0000000000000008",
      ]);
      expect(topError(parsed)).toContain("in dxgi.dll+0x2e6e66");
      expect(topError(parsed)).toContain("write of 0000000000000008");
   });

   it("does not describe the manual launch placeholder as an attached PID", () => {
      expect(parseOverlayLine("START mode=manual target=0").text).toContain("waiting for the prepared Roblox session");
   });
});

describe("injector exit code diagnostics", () => {
   it("maps NTSTATUS overlay exit codes accurately", () => {
      expect(parseInjectorLine("OVERLAY exited renderer=1234 exit-code=3221225477").text)
         .toContain("access violation (0xC0000005)");
      expect(parseInjectorLine("OVERLAY exited renderer=1234 exit-code=3221225501").text)
         .toContain("illegal instruction (0xC000001D)");
      expect(parseInjectorLine("OVERLAY exited renderer=1234 exit-code=3221225622").text)
         .toContain("privileged instruction (0xC0000096)");
      expect(parseInjectorLine("OVERLAY exited renderer=1234 exit-code=3221225725").text)
         .toContain("stack overflow (0xC00000FD)");
      // 3221225688 is 0xC00000D8 (not illegal/privileged instruction)
      expect(parseInjectorLine("OVERLAY exited renderer=1234 exit-code=3221225688").text)
         .toBe("Overlay (PID 1234) exited with code 0xC00000D8");
      expect(parseInjectorLine("OVERLAY exited renderer=1234 exit-code=0")).toMatchObject({
         text: "Overlay exited cleanly (PID 1234)",
         kind: "plain",
      });
   });
});
