// The scene behind the builder: a road drawn in perspective, our kart on it, and the HUD. It only shows what the
// build reports; nothing here changes the build. 30 frames a second at most, so the compiler keeps the processor.
const Race = (() => {
  const $ = id => document.getElementById(id);
  const screen = $('screen'), canvas = $('road'), g = canvas.getContext('2d');
  const calm = matchMedia('(prefers-reduced-motion: reduce)');
  const load = src => { const i = new Image(); i.src = src; i.onload = () => draw(); return i; };
  const kart = load('art/kart-back.webp');
  const SEG = 200, SEEN = 70, HALF = 1150, CAM = 900, DEPTH = .92;
  let w = 0, h = 0, z = 0, speed = 0, aim = 0, x = 0, boost = 0, seen = true, last = 0, sky = 0, lines = [0], bits = [], time = 0, mid = .5;

  const bend = i => i < 24 ? 0 : 3.2 * Math.sin(i * .021) + 2.4 * Math.sin(i * .009 + 1);
  const rise = i => i < 12 ? 0 : 520 * Math.sin((i - 12) * .035) * Math.min(1, (i - 12) / 60);
  const quad = (c, a, b, d, e, f, k, l, m) => { g.fillStyle = c; g.beginPath(); g.moveTo(a, b); g.lineTo(d, e); g.lineTo(f, k); g.lineTo(l, m); g.fill(); };

  const place = () => screen.dataset.state === 'menu' && w > h ? .73 : .5; // beside the menu, else in the middle

  function size() {
    const r = canvas.getBoundingClientRect(), s = Math.min(devicePixelRatio || 1, 1400 / Math.max(r.width, 1), 2);
    w = canvas.width = Math.max(1, Math.round(r.width * s)); h = canvas.height = Math.max(1, Math.round(r.height * s));
    draw();
  }

  function hills(y, amp, step, colour, shift) {
    g.fillStyle = colour; g.beginPath(); g.moveTo(0, y + 4);
    for (let px = 0; px < w * 1.03; px += w / 48) { const t = px / w * step + shift; g.lineTo(px, y - amp * (.55 + .3 * Math.sin(t) + .25 * Math.sin(t * 2.3 + 1))); }
    g.lineTo(w, y + 4); g.fill();
  }
  function cloud(cx, cy, r) {
    g.fillStyle = '#fff'; g.beginPath();
    for (const [a, b, c] of [[-1.5, 0, .7], [-.5, -.5, 1], [.6, -.25, .85], [1.6, 0, .6]]) { g.moveTo(cx + a * r + c * r, cy + b * r); g.arc(cx + a * r, cy + b * r, c * r, 0, 7); }
    g.rect(cx - 2.1 * r, cy - .1 * r, 4.2 * r, .75 * r); g.fill();
  }

  function draw() {
    if (!w) return;
    if (calm.matches || !last) mid = place(); // (else it slides there, tick)
    const horizon = h * .5, scale = w > h ? w / 2 : h * .62;
    let s = g.createLinearGradient(0, 0, 0, horizon); s.addColorStop(0, '#1674f5'); s.addColorStop(1, '#a4dcff');
    g.fillStyle = s; g.fillRect(0, 0, w, h);
    g.fillStyle = '#ffe23d'; g.beginPath(); g.arc(w * .8 - sky * w * .02, h * .15, h * .055, 0, 7); g.fill();
    const span = w * 1.4;
    for (const [a, b, r] of [[.1, .3, .035], [.62, .26, .028], [.93, .36, .04], [1.2, .2, .03]]) cloud(((a * w - sky * w * .06 + time * w * .004) % span + span) % span - w * .2, h * b, h * r);
    hills(horizon + h * .02, h * .15, 6, '#4d8fe6', sky * .25); hills(horizon + h * .03, h * .09, 11, '#2ea36a', sky * .5);
    g.fillStyle = '#7ed23f'; g.fillRect(0, horizon + h * .02, w, h);

    const base = Math.floor(z / SEG), part = z / SEG - base, here = rise(base) + (rise(base + 1) - rise(base)) * part;
    const middle = w * mid, pts = []; let cx = 0, dx = -bend(base) * part;
    for (let n = 0; n <= SEEN; n++) {
      const i = base + n, d = Math.max((n - part) * SEG, 60) / 1000 + DEPTH * .35, p = DEPTH / d;
      pts.push({ i, x: middle + (cx * 14 - x * HALF * .5) * p / 1000 * scale * .62, y: horizon + (CAM + here - rise(i)) * p / 1000 * scale * .62, r: HALF * p / 1000 * scale * .62, p });
      cx += dx; dx += bend(i);
    }
    for (let n = SEEN - 1; n >= 0; n--) {
      const a = pts[n], b = pts[n + 1], odd = (a.i >> 1) & 1;
      if (b.y < a.y) {
        g.fillStyle = odd ? '#74c936' : '#83d844'; g.fillRect(0, b.y - 1, w, a.y - b.y + 2);
        const k = 1.13;
        quad(odd ? '#e9281f' : '#fff', a.x - a.r * k, a.y + 1, a.x + a.r * k, a.y + 1, b.x + b.r * k, b.y - 1, b.x - b.r * k, b.y - 1);
        quad(odd ? '#6b7489' : '#717a90', a.x - a.r, a.y + 1, a.x + a.r, a.y + 1, b.x + b.r, b.y - 1, b.x - b.r, b.y - 1);
        if ((a.i & 7) < 3) quad('#fff', a.x - a.r * .018, a.y, a.x + a.r * .018, a.y, b.x + b.r * .018, b.y - 1, b.x - b.r * .018, b.y - 1);
      }
      for (const side of [-1, 1]) { // the checkered barrier
        const ax = a.x + side * a.r * 1.5, bx = b.x + side * b.r * 1.5, ah = a.r * .26, bh = b.r * .26;
        for (let q = 0; q < 2; q++) quad((a.i + q) & 1 ? '#2f63f2' : '#cfe4ff', ax, a.y - ah * q, bx, b.y - bh * q, bx, b.y - bh * (q + 1), ax, a.y - ah * (q + 1));
        quad('#070b52', ax, a.y - ah * 2, bx, b.y - bh * 2, bx, b.y - bh * 2.12, ax, a.y - ah * 2.12);
        const kind = (a.i * 7 + (side > 0 ? 5 : 0)) % 23;
        if (kind < 3) { // trees and flags behind it
          const tx = a.x + side * a.r * (1.85 + kind * .3), t = a.r;
          if (kind === 2) { g.fillStyle = '#070b52'; g.fillRect(tx - t * .015, a.y - t * 1.25, t * .03, t * 1.25); quad('#ffd52e', tx, a.y - t * 1.25, tx + t * .36, a.y - t * 1.1, tx, a.y - t * .95, tx, a.y - t); }
          else { g.fillStyle = '#7a4a2a'; g.fillRect(tx - t * .04, a.y - t * .4, t * .08, t * .4); g.fillStyle = '#1c8a50'; g.beginPath(); g.ellipse(tx, a.y - t * .8, t * .27, t * .52, 0, 0, 7); g.fill(); g.fillStyle = '#39b56c'; g.beginPath(); g.ellipse(tx - t * .07, a.y - t * .92, t * .13, t * .3, 0, 0, 7); g.fill(); }
        }
      }
      if (lines.includes(a.i)) gantry(a, b);
    }
    drawKart();
    for (const b of bits) { g.fillStyle = b.c; g.save(); g.translate(b.x * w, b.y * h); g.rotate(b.a); g.fillRect(-b.s * h, -b.s * h * .6, b.s * h * 2, b.s * h * 1.2); g.restore(); }
    if (boost > .05 && !calm.matches) { // speed lines
      g.strokeStyle = 'rgba(255,255,255,.75)'; g.lineWidth = h * .006; g.beginPath();
      for (let k = 0; k < 16; k++) { const a = k * 2.399 + Math.floor(time * 14), r = w * (.36 + .1 * ((k * 37) % 5) / 5); g.moveTo(middle + Math.cos(a) * r, horizon + Math.sin(a) * r * .7); g.lineTo(middle + Math.cos(a) * r * (1.12 + boost * .3), horizon + Math.sin(a) * r * .7 * (1.12 + boost * .3)); }
      g.stroke();
    }
  }

  function gantry(a, b) { // the start and lap line: checkers on the road, an arch over it
    for (let r = 0; r < 2; r++) for (let k = 0; k < 14; k++) {
      const u = (k / 7 - 1), v = (k + 1) / 7 - 1, m = r / 2, o = (r + 1) / 2, mix = (p, q, t) => p + (q - p) * t;
      quad((k + r) & 1 ? '#fff' : '#12163c', mix(a.x + a.r * u, b.x + b.r * u, m), mix(a.y, b.y, m), mix(a.x + a.r * v, b.x + b.r * v, m), mix(a.y, b.y, m), mix(a.x + a.r * v, b.x + b.r * v, o), mix(a.y, b.y, o), mix(a.x + a.r * u, b.x + b.r * u, o), mix(a.y, b.y, o));
    }
    const t = a.r, top = a.y - t * 1.32, H = t * .3;
    g.fillStyle = '#070b52'; for (const sd of [-1, 1]) g.fillRect(a.x + sd * t * 1.28 - t * .06, top, t * .12, t * 1.32);
    g.fillRect(a.x - t * 1.36, top - t * .03, t * 2.72, H + t * .06); g.fillStyle = '#1f55f5'; g.fillRect(a.x - t * 1.33, top, t * 2.66, H);
    for (let k = 0; k < 5; k++) for (let r = 0; r < 3; r++) for (const sd of [0, 1]) { g.fillStyle = (k + r) & 1 ? '#fff' : '#12163c'; g.fillRect(a.x - t * 1.33 + (sd ? 2.16 : 0) * t + k * t * .1, top + r * H / 3, t * .1 + .5, H / 3 + .5); }
    if (t > 40) { g.font = '900 ' + H * .66 + 'px Nunito, system-ui'; g.textAlign = 'center'; g.textBaseline = 'middle'; g.fillStyle = '#ffd52e'; g.fillText('PortableKart', a.x, top + H * .54, t * 1.5); }
  }

  function drawKart() {
    if (!kart.naturalWidth) return;
    const mobile = w < h, k = (mobile ? w * .5 : Math.min(w * .27, h * .5)) * (1 + boost * .04), kh = k * kart.naturalHeight / kart.naturalWidth;
    const turn = speed > .05 ? bend(Math.floor(z / SEG) + 3) * .011 : 0;
    const menu = screen.dataset.state === 'menu', px = w * mid, py = h * (mobile && menu ? .9 : .885) - (h * .02) + Math.sin(time * 31) * h * .0016 * Math.max(.4, Math.min(1, speed));
    g.fillStyle = 'rgba(20,24,70,.38)'; g.beginPath(); g.ellipse(px, py, k * .53, kh * .13, 0, 0, 7); g.fill();
    if (boost > .05) for (const sd of [-1, 1]) { const f = kh * (.28 + .22 * boost + .06 * Math.sin(time * 50 + sd)); for (const [c, q] of [['#ff7a1a', 1], ['#ffe14a', .6]]) { g.fillStyle = c; g.beginPath(); g.ellipse(px + sd * k * .19, py - kh * .27 + f * .25 * q, f * .42 * q, f * .62 * q, 0, 0, 7); g.fill(); } }
    g.save(); g.translate(px, py); g.rotate(turn * .9); g.transform(1, 0, -turn * 2.4, 1, 0, 0); g.drawImage(kart, -k / 2, -kh, k, kh); g.restore();
  }

  function tick(now) {
    requestAnimationFrame(tick);
    if (!seen || document.hidden || now - last < 32) return;
    const dt = Math.min(.1, (now - last) / 1000); last = now;
    if (calm.matches) return;
    time += dt; mid += (place() - mid) * Math.min(1, dt * 5);
    speed += (aim - speed) * Math.min(1, dt * 1.6); boost = Math.max(0, boost - dt * 1.4);
    z += (speed * 5200 + boost * 5200) * dt;
    const c = bend(Math.floor(z / SEG)); sky += c * speed * dt * .035; x += (-c * .035 * speed - x) * dt * 2;
    for (const b of bits) { b.x += b.vx * dt; b.y += b.vy * dt; b.vy += .55 * dt; b.a += b.w * dt; }
    if (bits.length) bits = bits.filter(b => b.y < 1.1);
    draw();
  }

  // the course map: one lap a stage, the dots are the files being compiled
  const way = 'M40 92 C12 92 10 58 30 50 C52 42 50 26 74 18 C104 8 122 30 118 46 C114 64 138 66 150 48 C164 26 204 30 206 62 C208 94 178 100 156 94 C128 86 112 96 92 94 Z';
  document.querySelectorAll('#map path').forEach(p => p.setAttribute('d', way));
  const path = document.querySelector('#map .way'), long = path.getTotalLength();
  const spot = (el, t) => { const p = path.getPointAtLength(long * (((t % 1) + 1) % 1)); el.setAttribute('cx', p.x); el.setAttribute('cy', p.y); };

  function lap(n, t) {
    $('lap').textContent = n ? 'Lap ' + n + '/3' : 'Grid';
    spot($('me'), t); document.querySelector('#map .done').style.strokeDasharray = Math.max(0, t * 100) + ' 100';
  }
  function item(name) { const i = $('item'), src = 'art/' + name + '.webp'; if (i.getAttribute('src') === src) return; i.src = src; i.classList.remove('roll'); void i.offsetWidth; i.classList.add('roll'); }
  function karts(n, t) { const d = $('dots'); while (d.childElementCount < n) d.append(document.createElementNS('http://www.w3.org/2000/svg', 'circle')); while (d.childElementCount > n) d.lastChild.remove(); [...d.children].forEach((c, i) => { c.setAttribute('r', 5); spot(c, t + .05 * (i + 1)); }); }

  new ResizeObserver(size).observe(canvas);
  new IntersectionObserver(e => { seen = e[0].isIntersecting; }).observe(screen);
  calm.addEventListener('change', draw);
  lap(0, 0); requestAnimationFrame(tick);
  return {
    lap, item, karts,
    drive(v) { aim = v; },
    push() { boost = Math.min(1, boost + .8); },
    line() { lines = [lines[0], Math.floor(z / SEG) + 46].slice(-2); },
    grid() { z = 0; speed = aim = boost = x = 0; lines = [11]; bits = []; draw(); },
    confetti() { if (calm.matches) return; for (let i = 0; i < 90; i++) bits.push({ x: Math.random(), y: -Math.random() * .7, vx: (Math.random() - .5) * .1, vy: .12 + Math.random() * .2, a: Math.random() * 6, w: (Math.random() - .5) * 9, s: .006 + Math.random() * .006, c: ['#ffd52e', '#e9281f', '#58a8ff', '#fff', '#35c42b'][i % 5] }); },
    redraw: draw
  };
})();
Race.grid();
