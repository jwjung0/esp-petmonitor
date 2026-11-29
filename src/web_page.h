#pragma once
#include <Arduino.h>

static const char WEB_PAGE_HTML[] PROGMEM = R"HOMECAMHTML(
<!DOCTYPE html>
<html lang="en">
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <title>HomeCam</title>
  <style>
    :root {
      --bg: #0c1016;
      --panel: #151a22;
      --text: #e7ecf2;
      --muted: #8a93a3;
      --accent: #4aa3ff;
      --mov: #ff8a3d;
      --occ: #4cd4a0;
      --border: #2a3140;
    }
    * { box-sizing: border-box; }
    body {
      margin: 0;
      font-family: "Segoe UI", system-ui, sans-serif;
      background: radial-gradient(900px 480px at 15% -10%, #1a2740 0%, var(--bg) 55%);
      color: var(--text);
      min-height: 100vh;
    }
    main {
      max-width: 48rem;
      margin: 0 auto;
      padding: 1rem 1rem 2.5rem;
    }
    h1 {
      font-size: 1.55rem;
      letter-spacing: .02em;
      margin: 0 0 .2rem;
    }
    .sub { color: var(--muted); margin: 0 0 1rem; font-size: .92rem; }
    .panel {
      background: var(--panel);
      border: 1px solid var(--border);
      border-radius: .55rem;
      padding: .9rem 1rem 1rem;
      margin-bottom: 1rem;
    }
    .panel-head {
      display: flex;
      align-items: center;
      justify-content: space-between;
      gap: .75rem;
      margin-bottom: .75rem;
    }
    .panel-head h2 {
      margin: 0;
      font-size: 1.05rem;
      font-weight: 650;
      letter-spacing: .01em;
    }
    .switch-row {
      display: flex;
      align-items: center;
      gap: .55rem;
    }
    .switch-row .label {
      font-size: .85rem;
      color: var(--muted);
    }
    .switch {
      position: relative;
      width: 3.6rem;
      height: 1.7rem;
      border: none;
      border-radius: 999px;
      background: #2a3342;
      cursor: pointer;
      padding: 0;
      flex: 0 0 auto;
      transition: background .18s ease;
    }
    .switch.on { background: var(--accent); }
    .switch .knob {
      position: absolute;
      top: .18rem;
      left: .18rem;
      width: 1.34rem;
      height: 1.34rem;
      border-radius: 50%;
      background: #fff;
      transition: transform .18s ease;
      box-shadow: 0 1px 3px rgba(0,0,0,.35);
    }
    .switch.on .knob { transform: translateX(1.9rem); }
    .cam {
      background: #000;
      border: 1px solid var(--border);
      border-radius: .45rem;
      overflow: hidden;
      aspect-ratio: 4 / 3;
    }
    .cam img {
      display: block;
      width: 100%;
      height: 100%;
      object-fit: contain;
      background: #000;
    }
    .cam.off { display: flex; align-items: center; justify-content: center; }
    .cam.off::after {
      content: "Video off";
      color: var(--muted);
      font-size: .95rem;
    }
    .cam.off img { display: none; }
    .readout {
      display: flex;
      gap: 1rem;
      align-items: baseline;
      background: #0f141c;
      border: 1px solid var(--border);
      border-radius: .45rem;
      padding: .85rem 1rem;
      margin-bottom: .65rem;
    }
    .mode { font-weight: 700; font-size: 1.05rem; min-width: 3.5rem; }
    .mode.mov { color: var(--mov); }
    .mode.occ { color: var(--occ); }
    .mode.none { color: var(--muted); }
    .dis { font-size: 1.65rem; font-variant-numeric: tabular-nums; }
    .unit { color: var(--muted); margin-left: .2rem; }
    .hint { color: var(--muted); font-size: .82rem; margin: 0 0 .75rem; }
    canvas {
      width: 100%;
      height: 200px;
      background: #0f141c;
      border: 1px solid var(--border);
      border-radius: .45rem;
      display: block;
    }
    .legend {
      display: flex;
      gap: 1rem;
      color: var(--muted);
      font-size: .85rem;
      margin: .45rem 0 0;
    }
    .legend span::before {
      content: "";
      display: inline-block;
      width: .65rem;
      height: .65rem;
      border-radius: 50%;
      margin-right: .3rem;
      vertical-align: -1px;
    }
    .legend .mov::before { background: var(--mov); }
    .legend .occ::before { background: var(--occ); }
  </style>
</head>
<body>
  <main>
    <h1>HomeCam</h1>
    <p class="sub">Camera + 24 GHz radar (MOV / OCC breathing proxy)</p>

    <section class="panel" id="camPanel">
      <div class="panel-head">
        <h2>Camera</h2>
        <div class="switch-row">
          <span class="label">Video</span>
          <button type="button" id="videoSw" class="switch on" aria-pressed="true" title="Video on/off">
            <span class="knob"></span>
          </button>
        </div>
      </div>
      <div class="cam" id="camBox"><img id="stream" alt="camera" src=""></div>
    </section>

    <section class="panel" id="radarPanel">
      <div class="panel-head">
        <h2>Radar</h2>
        <div class="switch-row">
          <span class="label">Filter</span>
          <button type="button" id="filterSw" class="switch on" aria-pressed="true" title="Kalman filter on/off">
            <span class="knob"></span>
          </button>
        </div>
      </div>
      <div class="readout">
        <div id="mode" class="mode none">NONE</div>
        <div><span id="dis" class="dis">—</span><span class="unit">m</span></div>
      </div>
      <p class="hint" id="lagHint">age — · poll —</p>
      <p class="hint">OCC ≈ small motion / presence · MOV ≈ larger motion</p>
      <canvas id="chart" width="800" height="200"></canvas>
      <div class="legend"><span class="mov">MOV</span><span class="occ">OCC</span></div>
    </section>
  </main>
  <script>
    (function () {
      const modeEl = document.getElementById("mode");
      const disEl = document.getElementById("dis");
      const canvas = document.getElementById("chart");
      const ctx = canvas.getContext("2d");
      let img = document.getElementById("stream");
      const camBox = document.getElementById("camBox");
      const videoSw = document.getElementById("videoSw");
      const filterSw = document.getElementById("filterSw");
      const WIN_MS = 60000;
      const pts = [];
      let videoOn = true;
      let filterOn = true;
      let filtQ = 0.05;
      let filtR = 0.4;
      let filterSynced = false;
      let filterBusy = false;
      let videoStartTimer = null;
      let liveBusy = false;
      const lagHint = document.getElementById("lagHint");

      function setSwitch(el, on) {
        el.classList.toggle("on", on);
        el.setAttribute("aria-pressed", on ? "true" : "false");
      }

      function streamUrl() {
        return location.protocol + "//" + location.hostname + ":81/stream?" + Date.now();
      }

      function bindStreamImg(el) {
        img = el;
        img.onerror = function () {
          if (!videoOn) return;
          setTimeout(function () {
            if (videoOn && img) img.src = streamUrl();
          }, 1500);
        };
      }

      // MJPEG multipart keeps the TCP session open until the browser
      // aborts it. Clearing src alone is not enough on many browsers;
      // window.stop() forces the abort so :81 can accept a new /stream.
      function abortMjpeg() {
        try { window.stop(); } catch (e) { /* ignore */ }
        if (!img) return;
        img.onload = null;
        img.onerror = null;
        img.removeAttribute("src");
        img.src = "";
      }

      function stopStream() {
        if (videoStartTimer) {
          clearTimeout(videoStartTimer);
          videoStartTimer = null;
        }
        abortMjpeg();
      }

      function startStream() {
        if (videoStartTimer) {
          clearTimeout(videoStartTimer);
          videoStartTimer = null;
        }
        abortMjpeg();
        const fresh = document.createElement("img");
        fresh.id = "stream";
        fresh.alt = "camera";
        if (img && img.parentNode) {
          img.replaceWith(fresh);
        } else {
          camBox.appendChild(fresh);
        }
        bindStreamImg(fresh);
        // Give the ESP stream handler time to notice disconnect and
        // free the socket / camera framebuffer before reconnecting.
        videoStartTimer = setTimeout(function () {
          videoStartTimer = null;
          if (videoOn && img) img.src = streamUrl();
        }, 600);
      }

      function applyVideo(on) {
        videoOn = on;
        setSwitch(videoSw, on);
        camBox.classList.toggle("off", !on);
        if (on) {
          startStream();
        } else {
          stopStream();
        }
      }

      videoSw.addEventListener("click", function () {
        applyVideo(!videoOn);
      });

      bindStreamImg(img);

      async function applyFilter(on) {
        if (filterBusy) return;
        filterBusy = true;
        setSwitch(filterSw, on);
        try {
          const q = "filter_on=" + (on ? "1" : "0") +
            "&filt_q=" + encodeURIComponent(filtQ) +
            "&filt_r=" + encodeURIComponent(filtR);
          const r = await fetch("/api/filter?" + q, { method: "POST" });
          const j = await r.json();
          if (j.ok) {
            filterOn = !!j.filter_on;
            if (j.filt_q != null) filtQ = Number(j.filt_q);
            if (j.filt_r != null) filtR = Number(j.filt_r);
          } else {
            filterOn = on;
          }
        } catch (e) {
          filterOn = on;
        }
        setSwitch(filterSw, filterOn);
        filterBusy = false;
      }

      filterSw.addEventListener("click", function () {
        applyFilter(!filterOn);
      });

      function draw() {
        const w = canvas.width, h = canvas.height;
        ctx.clearRect(0, 0, w, h);
        ctx.strokeStyle = "#2a3140";
        ctx.lineWidth = 1;
        for (let i = 1; i < 4; i++) {
          const y = (h * i) / 4;
          ctx.beginPath(); ctx.moveTo(0, y); ctx.lineTo(w, y); ctx.stroke();
        }
        const now = Date.now();
        while (pts.length && now - pts[0].t > WIN_MS) pts.shift();
        if (pts.length < 2) return;
        let maxD = 1;
        for (const p of pts) if (p.d > maxD) maxD = p.d;
        ctx.lineWidth = 2;
        ctx.beginPath();
        for (let i = 0; i < pts.length; i++) {
          const p = pts[i];
          const x = ((p.t - (now - WIN_MS)) / WIN_MS) * w;
          const y = h - (p.d / maxD) * (h - 8) - 4;
          if (i === 0) ctx.moveTo(x, y); else ctx.lineTo(x, y);
        }
        ctx.strokeStyle = "#4aa3ff";
        ctx.stroke();
        for (const p of pts) {
          const x = ((p.t - (now - WIN_MS)) / WIN_MS) * w;
          const y = h - (p.d / maxD) * (h - 8) - 4;
          ctx.fillStyle = p.m === "mov" ? "#ff8a3d" : (p.m === "occ" ? "#4cd4a0" : "#8a93a3");
          ctx.beginPath(); ctx.arc(x, y, 2.5, 0, Math.PI * 2); ctx.fill();
        }
      }

      async function tick() {
        if (liveBusy) return;
        liveBusy = true;
        const t0 = Date.now();
        try {
          const r = await fetch("/api/live");
          const rtt = Date.now() - t0;
          const j = await r.json();
          if (!filterSynced) {
            filterOn = !!j.filter_on;
            if (j.filt_q != null) filtQ = Number(j.filt_q);
            if (j.filt_r != null) filtR = Number(j.filt_r);
            setSwitch(filterSw, filterOn);
            filterSynced = true;
          } else if (!filterBusy && typeof j.filter_on === "boolean") {
            filterOn = j.filter_on;
            setSwitch(filterSw, filterOn);
          }
          const m = j.mode || "none";
          modeEl.textContent = m.toUpperCase();
          modeEl.className = "mode " + m;
          if (m === "none") {
            disEl.textContent = "—";
          } else {
            disEl.textContent = Number(j.dis).toFixed(2);
            pts.push({ t: Date.now(), d: Number(j.dis), m: m });
          }
          const age = (j.age_ms != null) ? Number(j.age_ms) : NaN;
          const ageStr = isFinite(age) ? (age < 1000 ? age + "ms" : (age / 1000).toFixed(1) + "s") : "—";
          lagHint.textContent = "age " + ageStr + " · poll " + rtt + "ms";
          draw();
        } catch (e) { /* SoftAP hiccup */ }
        liveBusy = false;
      }
      setInterval(tick, 250);
      tick();
      applyVideo(true);
    })();
  </script>
</body>
</html>

)HOMECAMHTML";
