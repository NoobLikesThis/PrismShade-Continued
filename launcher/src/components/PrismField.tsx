import { useEffect, useRef } from "react";

import { hasWebGl, useAppearance, useWindowVisible } from "../appearance";
import type { Rgb } from "../colour";

interface PrismFieldProps {
   // 0 to 1: how bright and how fast the light moves.
   energy: number;
   tint: Rgb;
   className?: string;
}

const VERTEX = `attribute vec2 aPosition;
void main() {
   gl_Position = vec4(aPosition, 0.0, 1.0);
}`;

// A beam of white light enters from the left, meets a tilted glass square (the logo's shape) and
// leaves as a fan of spectral bands. Film grain sits on top, and the pointer tilts the glass.
const FRAGMENT = `precision highp float;

uniform vec2 uResolution;
uniform float uTime;
uniform float uEnergy;
uniform vec2 uPointer;
uniform vec3 uTint;

float hash(vec2 p) {
   p = fract(p * vec2(123.34, 456.21));
   p += dot(p, p + 45.32);
   return fract(p.x * p.y);
}

float noise(vec2 p) {
   vec2 i = floor(p);
   vec2 f = fract(p);
   f = f * f * (3.0 - 2.0 * f);
   return mix(mix(hash(i), hash(i + vec2(1.0, 0.0)), f.x), mix(hash(i + vec2(0.0, 1.0)), hash(i + vec2(1.0, 1.0)), f.x), f.y);
}

mat2 rotation(float angle) {
   float s = sin(angle);
   float c = cos(angle);
   return mat2(c, -s, s, c);
}

float roundedBox(vec2 p, vec2 halfSize, float radius) {
   vec2 q = abs(p) - halfSize + radius;
   return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - radius;
}

vec3 spectrum(float t) {
   return 0.5 + 0.5 * cos(6.28318 * (t + vec3(0.0, 0.33, 0.67)));
}

void main() {
   vec2 uv = (gl_FragCoord.xy - 0.5 * uResolution) / uResolution.y;
   float aspect = uResolution.x / uResolution.y;
   vec2 centre = vec2(aspect * 0.5 - 1.02, 0.02);
   float energy = clamp(uEnergy, 0.0, 1.0);

   vec3 colour = mix(vec3(0.012, 0.022, 0.06), uTint * 0.22, smoothstep(-aspect * 0.5, aspect * 0.5, uv.x));
   colour += uTint * 0.05 * noise(uv * 3.0 + uTime * 0.05);

   float tilt = -0.2 + uPointer.x * 0.1 + 0.025 * sin(uTime * 0.5);
   vec2 local = rotation(-tilt) * (uv - centre);
   float body = roundedBox(local, vec2(0.2), 0.06);

   float slope = 0.1 + uPointer.y * 0.12;
   float beamDistance = uv.y - centre.y - (uv.x - centre.x) * slope;
   float beamMask = step(uv.x, centre.x - 0.14);
   float beam = exp(-abs(beamDistance) * 150.0) * beamMask * (0.35 + 0.65 * energy);
   beam *= 0.8 + 0.2 * sin(uv.x * 26.0 - uTime * 3.0);
   colour += vec3(1.0, 0.97, 0.92) * beam * 0.9;

   vec2 fan = uv - (centre + vec2(0.16, 0.0));
   float radius = length(fan);
   float angle = atan(fan.y, fan.x);
   float spread = 0.3 + 0.34 * energy + uPointer.y * 0.08;
   float t = clamp((angle + spread) / (2.0 * spread), 0.0, 1.0);
   float inside = smoothstep(0.0, 0.05, t) * smoothstep(1.0, 0.95, t) * step(0.0, fan.x);
   float falloff = exp(-radius * (1.25 - 0.75 * energy));
   float pulse = 0.65 + 0.35 * sin(radius * 22.0 - uTime * (1.2 + 3.0 * energy) + t * 5.0);
   vec3 bands = spectrum(t * 0.85 + 0.02 * sin(uTime * 0.3));
   colour += bands * inside * falloff * pulse * (0.36 + 1.0 * energy);

   float fill = smoothstep(0.006, -0.006, body);
   vec3 glass = mix(vec3(0.03, 0.055, 0.13), uTint * 0.35, 0.35 + 0.25 * noise(local * 9.0 + uTime * 0.1));
   glass += spectrum(local.x * 3.0 + local.y * 2.0 + uTime * 0.1) * 0.06 * (0.4 + energy);
   colour = mix(colour, glass, fill * 0.92);

   float edge = exp(-abs(body) * 120.0);
   colour += (uTint * 0.9 + 0.2) * edge * (0.18 + 0.4 * energy);

   float vignette = smoothstep(1.25, 0.2, length(uv * vec2(0.8, 1.0)));
   colour *= 0.55 + 0.45 * vignette;

   float grain = hash(gl_FragCoord.xy + floor(uTime * 24.0) * 17.0) - 0.5;
   colour += grain * 0.07;

   gl_FragColor = vec4(colour, 1.0);
}`;

function compile(gl: WebGLRenderingContext, type: number, source: string): WebGLShader | null {
   const shader = gl.createShader(type);

   if (shader === null) {
      return null;
   }

   gl.shaderSource(shader, source);
   gl.compileShader(shader);

   if (gl.getShaderParameter(shader, gl.COMPILE_STATUS) !== true) {
      gl.deleteShader(shader);
      return null;
   }

   return shader;
}

function link(gl: WebGLRenderingContext): WebGLProgram | null {
   const vertex = compile(gl, gl.VERTEX_SHADER, VERTEX);
   const fragment = compile(gl, gl.FRAGMENT_SHADER, FRAGMENT);
   const program = gl.createProgram();

   if (vertex === null || fragment === null || program === null) {
      return null;
   }

   gl.attachShader(program, vertex);
   gl.attachShader(program, fragment);
   gl.linkProgram(program);
   gl.deleteShader(vertex);
   gl.deleteShader(fragment);

   return gl.getProgramParameter(program, gl.LINK_STATUS) === true ? program : null;
}

const SMOOTHING = 0.06;

export function PrismField({ energy, tint, className }: PrismFieldProps) {
   const canvas = useRef<HTMLCanvasElement>(null);
   const live = useRef({ energy, tint });
   const { animated, quality } = useAppearance();
   const visible = useWindowVisible();
   const running = animated && visible;
   const drawn = hasWebGl() && quality !== "low";

   live.current = { energy, tint };

   useEffect(() => {
      const element = canvas.current;

      if (element === null || !drawn) {
         return;
      }

      const gl = element.getContext("webgl", { antialias: false, alpha: false, powerPreference: "low-power" });

      if (gl === null) {
         return;
      }

      const program = link(gl);

      if (program === null) {
         return;
      }

      const buffer = gl.createBuffer();

      gl.bindBuffer(gl.ARRAY_BUFFER, buffer);
      gl.bufferData(gl.ARRAY_BUFFER, new Float32Array([-1, -1, 3, -1, -1, 3]), gl.STATIC_DRAW);
      gl.useProgram(program);

      const position = gl.getAttribLocation(program, "aPosition");

      gl.enableVertexAttribArray(position);
      gl.vertexAttribPointer(position, 2, gl.FLOAT, false, 0, 0);

      const uniforms = {
         resolution: gl.getUniformLocation(program, "uResolution"),
         time: gl.getUniformLocation(program, "uTime"),
         energy: gl.getUniformLocation(program, "uEnergy"),
         pointer: gl.getUniformLocation(program, "uPointer"),
         tint: gl.getUniformLocation(program, "uTint"),
      };

      const pixelRatio = Math.min(window.devicePixelRatio || 1, quality === "high" ? 1.5 : 1);
      let width = 0;
      let height = 0;
      let smoothEnergy = live.current.energy;
      const pointer = { x: 0, y: 0, tx: 0, ty: 0 };
      let frame = 0;
      let clock = 0;
      let last = performance.now();

      const resize = () => {
         const box = element.getBoundingClientRect();

         width = Math.max(1, Math.round(box.width * pixelRatio));
         height = Math.max(1, Math.round(box.height * pixelRatio));

         if (element.width !== width || element.height !== height) {
            element.width = width;
            element.height = height;
         }

         gl.viewport(0, 0, width, height);
      };

      const draw = (now: number) => {
         const delta = Math.min(0.1, (now - last) / 1000);

         last = now;
         clock += delta;
         smoothEnergy += (live.current.energy - smoothEnergy) * Math.min(1, SMOOTHING * delta * 60);
         pointer.x += (pointer.tx - pointer.x) * 0.08;
         pointer.y += (pointer.ty - pointer.y) * 0.08;

         gl.uniform2f(uniforms.resolution, width, height);
         gl.uniform1f(uniforms.time, clock);
         gl.uniform1f(uniforms.energy, smoothEnergy);
         gl.uniform2f(uniforms.pointer, pointer.x, pointer.y);
         gl.uniform3f(uniforms.tint, live.current.tint.r / 255, live.current.tint.g / 255, live.current.tint.b / 255);
         gl.drawArrays(gl.TRIANGLES, 0, 3);
      };

      const loop = (now: number) => {
         draw(now);
         frame = requestAnimationFrame(loop);
      };

      const onPointer = (event: PointerEvent) => {
         const box = element.getBoundingClientRect();

         pointer.tx = ((event.clientX - box.left) / box.width) * 2 - 1;
         pointer.ty = -(((event.clientY - box.top) / box.height) * 2 - 1);
      };

      const onLeave = () => {
         pointer.tx = 0;
         pointer.ty = 0;
      };

      const observer = new ResizeObserver(() => {
         resize();

         if (!running) {
            draw(performance.now());
         }
      });

      observer.observe(element);
      resize();

      const surface = element.parentElement ?? element;

      surface.addEventListener("pointermove", onPointer);
      surface.addEventListener("pointerleave", onLeave);

      if (running) {
         last = performance.now();
         frame = requestAnimationFrame(loop);
      } else {
         draw(performance.now());
      }

      return () => {
         cancelAnimationFrame(frame);
         observer.disconnect();
         surface.removeEventListener("pointermove", onPointer);
         surface.removeEventListener("pointerleave", onLeave);
         gl.deleteBuffer(buffer);
         gl.deleteProgram(program);
      };
   }, [drawn, running, quality]);

   if (!drawn) {
      return <div className={`prism-field prism-field--static ${className ?? ""}`} aria-hidden="true" />;
   }

   return <canvas ref={canvas} className={`prism-field ${className ?? ""}`} aria-hidden="true" />;
}
