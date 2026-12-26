/* Atmospheric falling snow overlay for the PrismShade launcher.
 * - Keeps snow visible across the dark canvas, margins, gutters, and Home hero sky
 * - Softly masks/attenuates flakes over readable cards, controls, inputs, and text blocks
 *   (no broken white snow crusts along card top borders)
 * - Gentle cursor air-wake parting; respects Snow, Animations: Reduced, Launcher visuals,
 *   and pauses automatically when unfocused or hidden.
 */
(() => {
  const WAKE_R = 44;

  // Content surfaces where bright snow dots should stay softly behind / attenuated
  // so labels, counts, sliders, inputs, checkboxes, and lists remain effortless to read.
  const MASK_SELECTORS = [
    '.topnav',
    '.glass-status',
    '.glass-icon-btn',
    '.glass-avatar',
    '.cinema-hero__copy',
    '.cinema-dock',
    '.page-header__text',
    '.settings__card',
    '.side-card',
    '.device-card',
    '.upscale-card',
    '.capture-card',
    '.captures-bar',
    '.fx-collection',
    '.fx-toolbar-bar',
    '.fx-install-bar',
    '.pack-card',
    '.quick-card',
    '.games-grid .game-card',
    '.detected-game',
    '.games-empty',
    '.captures-empty',
    '.log',
    '.diag__now',
    '.banner',
    '.home-alert',
    '.link-banner',
    '.search',
    '.dropdown__menu',
    '.wizard__content',
  ].join(',');

  const clamp = (v, lo, hi) => (v < lo ? lo : v > hi ? hi : v);

  function traceRoundedRect(ctx, x, y, w, h, r) {
    const rr = Math.min(r, w * 0.5, h * 0.5);
    if (rr <= 0.5) {
      ctx.rect(x, y, w, h);
      return;
    }
    ctx.moveTo(x + rr, y);
    ctx.lineTo(x + w - rr, y);
    ctx.arcTo(x + w, y, x + w, y + rr, rr);
    ctx.lineTo(x + w, y + h - rr);
    ctx.arcTo(x + w, y + h, x + w - rr, y + h, rr);
    ctx.lineTo(x + rr, y + h);
    ctx.arcTo(x, y + h, x, y + h - rr, rr);
    ctx.lineTo(x, y + rr);
    ctx.arcTo(x, y, x + rr, y, rr);
    ctx.closePath();
  }

  window.createSnowOverlay = function createSnowOverlay(canvas) {
    if (!canvas) return null;
    const ctx = canvas.getContext('2d', { alpha: true });
    if (!ctx) return null;

    let enabled = false;
    let paused = false;
    let focused = document.hasFocus();
    let quality = 'high';
    let raf = 0;
    let lastTs = 0;
    let lastDrawTs = 0;
    let width = 0;
    let height = 0;

    let flakes = [];
    let masks = [];

    const cursor = {
      inside: false,
      x: -9999,
      y: -9999,
      lastX: -9999,
      lastY: -9999,
      vx: 0,
      vy: 0,
      speed: 0,
    };

    function qualityDensity() {
      if (quality === 'low') return 0.45;
      if (quality === 'balanced') return 0.72;
      return 1.0;
    }

    function minFrameIntervalMs() {
      if (quality === 'low') return 40;      // ~25 fps
      if (quality === 'balanced') return 26; // ~38 fps
      return 0;                              // native display refresh
    }

    function spawnFlake(randomY = false) {
      const r = 1.05 + Math.random() * 1.45;
      return {
        x: Math.random() * Math.max(width, 1),
        y: randomY ? Math.random() * Math.max(height, 1) : -4 - Math.random() * 24,
        r,
        baseVy: 0.42 + r * 0.30 + Math.random() * 0.20,
        vx: 0,
        vy: 0.42 + r * 0.30,
        phase: Math.random() * Math.PI * 2,
        swayFreq: 0.55 + Math.random() * 0.55,
        swayAmp: 0.14 + Math.random() * 0.22,
        alpha: Math.random(),
      };
    }

    function ensureFlakes() {
      const base = clamp(Math.round((width * height) / 9500), 68, 150);
      const target = Math.max(24, Math.round(base * qualityDensity()));
      while (flakes.length < target) flakes.push(spawnFlake(true));
      if (flakes.length > target) flakes.length = target;
    }

    function scanMasks() {
      const nodes = document.querySelectorAll(MASK_SELECTORS);
      const next = [];
      for (let i = 0; i < nodes.length; i++) {
        const el = nodes[i];
        const r = el.getBoundingClientRect();
        if (r.width < 20 || r.height < 16) continue;
        if (r.bottom <= 0 || r.top >= height || r.right <= 0 || r.left >= width) continue;
        const cs = getComputedStyle(el);
        if (cs.display === 'none' || cs.visibility === 'hidden' || Number(cs.opacity) < 0.1) continue;
        const rad = Math.min(parseFloat(cs.borderTopLeftRadius) || 0, r.width * 0.5, r.height * 0.5, 24);
        next.push({ x: r.left, y: r.top, w: r.width, h: r.height, r: rad });
      }
      masks = next;
    }

    function resize() {
      const w = Math.max(1, window.innerWidth);
      const h = Math.max(1, window.innerHeight);
      if (w !== width || h !== height) {
        width = w;
        height = h;
        canvas.width = w;
        canvas.height = h;
        ensureFlakes();
      }
      scanMasks();
    }

    const DARK_STYLES = [
      'rgba(236, 242, 255, 0.34)',
      'rgba(242, 246, 255, 0.56)',
      'rgba(250, 252, 255, 0.80)',
    ];
    const LIGHT_STYLES = [
      'rgba(82, 102, 142, 0.26)',
      'rgba(74, 96, 138, 0.44)',
      'rgba(62, 84, 126, 0.62)',
    ];
    const buckets = [[], [], []];

    function step(now) {
      raf = 0;
      if (!enabled || paused || !focused || document.hidden) return;
      raf = requestAnimationFrame(step);

      const minGap = minFrameIntervalMs();
      if (minGap > 0 && lastDrawTs && now - lastDrawTs < minGap) return;
      lastDrawTs = now;

      const dt = lastTs ? clamp((now - lastTs) / 16.667, 0.25, 3) : 1;
      lastTs = now;

      if (cursor.inside) {
        if (cursor.lastX < -5000) {
          cursor.lastX = cursor.x;
          cursor.lastY = cursor.y;
        }
        const rawVx = (cursor.x - cursor.lastX) / dt;
        const rawVy = (cursor.y - cursor.lastY) / dt;
        cursor.vx = cursor.vx * 0.45 + clamp(rawVx, -16, 16) * 0.55;
        cursor.vy = cursor.vy * 0.45 + clamp(rawVy, -16, 16) * 0.55;
        cursor.speed = Math.hypot(cursor.vx, cursor.vy);
        cursor.lastX = cursor.x;
        cursor.lastY = cursor.y;
      } else {
        cursor.vx *= 0.7;
        cursor.vy *= 0.7;
        cursor.speed = 0;
      }

      ctx.clearRect(0, 0, width, height);
      const timeSec = now * 0.001;
      const wakeActive = cursor.inside && cursor.speed > 0.6;
      const wakeRSq = WAKE_R * WAKE_R;

      buckets[0].length = 0;
      buckets[1].length = 0;
      buckets[2].length = 0;

      for (let i = 0; i < flakes.length; i++) {
        const f = flakes[i];

        if (wakeActive) {
          const dx = f.x - cursor.x;
          const dy = f.y - cursor.y;
          const d2 = dx * dx + dy * dy;
          if (d2 < wakeRSq && d2 > 0.5) {
            const d = Math.sqrt(d2);
            const falloff = (1 - d / WAKE_R) * (1 - d / WAKE_R);
            const push = Math.min(1, cursor.speed / 12) * falloff;
            f.vx += ((dx / d) * 0.36 + cursor.vx * 0.038) * push;
            f.vy += ((dy / d) * 0.18 + cursor.vy * 0.024) * push;
          }
        }

        f.vx = clamp(f.vx, -2.2, 2.2) * Math.pow(0.92, dt);
        f.vy = clamp(f.vy, -1.0, 2.4);
        f.vy += (f.baseVy - f.vy) * 0.08 * dt;

        const sway = Math.sin(timeSec * f.swayFreq + f.phase) * f.swayAmp;
        f.x += (f.vx + sway) * dt;
        f.y += f.vy * dt;

        if (f.y > height + 6) {
          flakes[i] = spawnFlake(false);
          continue;
        }
        if (f.x < -8) f.x = width + 6;
        else if (f.x > width + 8) f.x = -6;

        const tier = f.alpha < 0.38 ? 0 : f.alpha < 0.76 ? 1 : 2;
        buckets[tier].push(f);
      }

      const styles = document.documentElement.dataset.theme === 'light' ? LIGHT_STYLES : DARK_STYLES;
      ctx.globalCompositeOperation = 'source-over';
      for (let t = 0; t < 3; t++) {
        const list = buckets[t];
        if (!list.length) continue;
        ctx.fillStyle = styles[t];
        ctx.beginPath();
        for (let i = 0; i < list.length; i++) {
          const f = list[i];
          ctx.moveTo(f.x + f.r, f.y);
          ctx.arc(f.x, f.y, f.r, 0, Math.PI * 2);
        }
        ctx.fill();
      }

      // Softly attenuate snow over readable cards, lists, inputs, and headers
      // so text stays crystal clear while snow drifts naturally around surfaces.
      if (masks.length > 0) {
        ctx.save();
        ctx.globalCompositeOperation = 'destination-out';
        ctx.fillStyle = 'rgba(0, 0, 0, 0.74)';
        ctx.beginPath();
        for (let i = 0; i < masks.length; i++) {
          const m = masks[i];
          traceRoundedRect(ctx, m.x, m.y, m.w, m.h, m.r);
        }
        ctx.fill();
        ctx.restore();
      }
    }

    function onPointerMove(e) {
      cursor.inside = true;
      cursor.x = e.clientX;
      cursor.y = e.clientY;
    }

    function onPointerLeave() {
      cursor.inside = false;
      cursor.lastX = -9999;
      cursor.lastY = -9999;
    }

    function syncLoop() {
      const shouldRun = enabled && !paused && focused && !document.hidden;
      canvas.hidden = !shouldRun;
      if (shouldRun && !raf) {
        resize();
        lastTs = 0;
        lastDrawTs = 0;
        raf = requestAnimationFrame(step);
      } else if (!shouldRun && raf) {
        cancelAnimationFrame(raf);
        raf = 0;
        if (!enabled || paused) ctx.clearRect(0, 0, width, height);
      } else if (!shouldRun && (!enabled || paused)) {
        ctx.clearRect(0, 0, width, height);
      }
    }

    function onBlur() {
      focused = false;
      onPointerLeave();
      syncLoop();
    }

    function onFocus() {
      focused = true;
      syncLoop();
    }

    window.addEventListener('pointermove', onPointerMove, { passive: true });
    window.addEventListener('pointerleave', onPointerLeave, { passive: true });
    window.addEventListener('blur', onBlur, { passive: true });
    window.addEventListener('focus', onFocus, { passive: true });

    let scanQueued = 0;
    let resizeQueued = 0;
    function scheduleScan() {
      if (scanQueued || !enabled || paused || !focused || document.hidden) return;
      scanQueued = requestAnimationFrame(() => {
        scanQueued = 0;
        if (enabled && !paused && focused && !document.hidden) scanMasks();
      });
    }
    function scheduleResize() {
      if (!enabled || paused || !focused || resizeQueued || document.hidden) return;
      resizeQueued = requestAnimationFrame(() => {
        resizeQueued = 0;
        if (!enabled || paused || !focused || document.hidden) return;
        resize();
      });
    }

    window.addEventListener('resize', scheduleResize, { passive: true });
    window.addEventListener('scroll', scheduleScan, { passive: true, capture: true });
    document.addEventListener('visibilitychange', syncLoop);

    const structureObserver = new MutationObserver(scheduleScan);
    structureObserver.observe(document.body, { childList: true, subtree: true });

    return {
      setEnabled(on) {
        enabled = Boolean(on);
        if (!enabled) masks = [];
        syncLoop();
      },
      setPaused(p) {
        paused = Boolean(p);
        syncLoop();
      },
      setQuality(nextQuality) {
        const normalized = nextQuality === 'low' || nextQuality === 'balanced' ? nextQuality : 'high';
        if (normalized !== quality) {
          quality = normalized;
          if (width > 0 && height > 0) ensureFlakes();
        }
      },
      rescan() {
        if (enabled && !paused && focused && !document.hidden) scanMasks();
      },
      destroy() {
        enabled = false;
        if (raf) {
          cancelAnimationFrame(raf);
          raf = 0;
        }
        if (scanQueued) {
          cancelAnimationFrame(scanQueued);
          scanQueued = 0;
        }
        if (resizeQueued) {
          cancelAnimationFrame(resizeQueued);
          resizeQueued = 0;
        }
        structureObserver.disconnect();
        window.removeEventListener('pointermove', onPointerMove);
        window.removeEventListener('pointerleave', onPointerLeave);
        window.removeEventListener('blur', onBlur);
        window.removeEventListener('focus', onFocus);
        window.removeEventListener('resize', scheduleResize);
        window.removeEventListener('scroll', scheduleScan, true);
        document.removeEventListener('visibilitychange', syncLoop);
        masks = [];
        ctx.clearRect(0, 0, width, height);
      },
    };
  };
})();
