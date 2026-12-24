(() => {
  const $ = id => document.getElementById(id);
  const screen = $('screen'), input = $('dump'), progress = $('progress'), status = $('status'), cancel = $('cancel'), result = $('result'), save = $('save');
  const STAGES = [['mode_missions', 'Get the tools'], ['stop_card', 'Translate'], ['class_3', 'Compile'], ['mode_gp', 'Link and check']];
  let builder = null, url = null, clock = 0, started = 0, stage = -1, splits = [];

  const pad = (n, k) => String(n).padStart(k, '0');
  const stamp = ms => Math.floor(ms / 60000) + ':' + pad(Math.floor(ms / 1000) % 60, 2) + '.' + pad(Math.floor(ms % 1000), 3);

  function state(name) { screen.dataset.state = name; Race.redraw(); }
  function show(title, text, art) { $('title').textContent = title; $('text').textContent = text; $('prize').src = 'art/' + art + '.webp'; result.hidden = false; state('end'); }
  function idle() { builder = null; clearInterval(clock); input.disabled = false; input.value = ''; cancel.hidden = true; progress.hidden = true; $('down').hidden = false; }
  function clear() { result.hidden = true; save.hidden = true; $('times').tBodies[0].replaceChildren(); if (url) URL.revokeObjectURL(url); url = null; }
  function menu(text) { clear(); Race.grid(); state('menu'); status.textContent = text; }
  function refuse(title, text) { Race.drive(0); status.textContent = 'Nothing was built.'; show(title, text, 'stop_card'); }

  // The build's stages as laps: the tools arrive on the grid, then translate, compile, link.
  function enter(n) {
    if (n <= stage) return;
    const now = performance.now();
    if (stage >= 0) splits[stage] = now - splits.from;
    splits.from = now; stage = n;
    Race.item(STAGES[n][0]);
    if (n === 1) { $('lights').classList.add('go'); Race.drive(.75); Race.push(); }
    if (n > 1) { Race.line(); Race.push(); Race.drive(n === 2 ? 1 : 1.25); }
  }
  let files = 0;
  function report(percent, text, info) {
    progress.value = percent; status.textContent = text; $('percent').textContent = Math.floor(percent);
    const n = percent < 8 ? 0 : percent < 35 ? 1 : percent < 93 ? 2 : 3, at = [0, 8, 35, 93, 100];
    if (n === 0) [...$('lights').children].forEach((l, i) => l.classList.toggle('on', percent > i * 2.6 + .1));
    enter(n);
    const t = n ? (percent - at[n]) / (at[n + 1] - at[n]) : 0;
    Race.lap(n, Math.min(.995, t));
    Race.karts(info && info.lanes || 0, t);
    if (info && info.done > files) { files = info.done; Race.push(); }
  }

  const able = typeof WebAssembly === 'object' && typeof Worker === 'function' && window.crypto && crypto.subtle && typeof DecompressionStream === 'function';
  if (!able || typeof PK === 'undefined') {
    status.textContent = 'This browser cannot run the builder. Try a recent Chrome, Edge or Safari on a computer.';
    return;
  }
  status.textContent = 'Ready when you are.';
  input.disabled = false;

  // The dump, checked; a trimmed one gets its FF padding back.
  async function readDump(file) {
    if (file.size > PK.dumpBytes || file.size < 0x100000) return null;
    const rom = new Uint8Array(PK.dumpBytes).fill(0xFF);
    rom.set(new Uint8Array(await file.arrayBuffer()));
    return await hex('SHA-1', rom) === PK.dump ? rom : null;
  }

  async function start(file) {
    if (!file || builder || input.disabled) return;
    clear();
    input.disabled = true;
    status.textContent = 'Checking your dump…';
    let rom;
    try { rom = await readDump(file); } catch (e) { idle(); return refuse('The file could not be read', 'Copy it to this device and choose it again.'); }
    if (!rom) {
      idle();
      return refuse('This dump is not supported', /\.(zip|7z|rar)$/i.test(file.name) ? 'Unpack the archive first and choose the .nds file.' : 'Use an unmodified dump of the first USA release (AMCE, version 0). Other regions and patched files don’t work.');
    }
    builder = new Builder(report);
    const mine = builder;
    started = performance.now(); stage = -1; splits = []; files = 0;
    $('lights').classList.remove('go'); [...$('lights').children].forEach(l => l.classList.remove('on'));
    Race.grid(); state('race');
    cancel.hidden = false; progress.hidden = false; $('down').hidden = true;
    clock = setInterval(() => { $('clock').textContent = stamp(performance.now() - started); }, 67);
    report(0, 'Getting ready…');
    try {
      const zipFile = await mine.run(rom), total = performance.now() - started;
      splits[stage] = performance.now() - splits.from;
      url = URL.createObjectURL(zipFile);
      save.href = url; save.download = 'PortableKart.zip'; save.hidden = false;
      const rows = STAGES.map((s, i) => [s[1], splits[i] || 0]).concat([['Total', total]]);
      $('times').tBodies[0].append(...rows.map(([name, ms], i) => { const r = document.createElement('tr'); if (i === rows.length - 1) r.className = 'sum'; for (const v of [name, stamp(ms)]) r.insertCell().textContent = v; return r; }));
      status.textContent = 'Built in ' + stamp(total).slice(0, -2);
      show('Your PortableKart is ready', 'Save it, unzip it and copy the PSP folder to your memory card.', 'mode_gp');
      Race.confetti(); Race.drive(.35);
      idle();
      save.focus({ preventScroll: true });
    } catch (e) {
      mine.stop();
      idle();
      if (e.name === 'AbortError') menu('Cancelled. Choose your dump to start again.');
      else refuse('The build stopped', (e.message || 'Unknown error') + ' If it happens again, close other tabs or try another browser.');
    }
  }

  input.addEventListener('change', () => start(input.files[0]));
  $('again').addEventListener('click', () => { menu('Ready when you are.'); input.focus({ preventScroll: true }); });
  cancel.addEventListener('click', () => { if (builder) builder.stop(); });
  window.addEventListener('beforeunload', e => { if (builder) e.preventDefault(); });
  // a file dropped anywhere on the page never replaces the page
  let over = 0;
  addEventListener('dragenter', e => { e.preventDefault(); over++; if (!builder) screen.classList.add('drop'); });
  addEventListener('dragleave', () => { if (--over <= 0) { over = 0; screen.classList.remove('drop'); } });
  addEventListener('dragover', e => e.preventDefault());
  addEventListener('drop', e => { e.preventDefault(); over = 0; screen.classList.remove('drop'); if (!builder && e.dataTransfer.files[0]) { scrollTo(0, 0); start(e.dataTransfer.files[0]); } });

  document.fonts && document.fonts.load('900 20px Nunito').then(Race.redraw, () => {});
})();

(() => { // the menu of modes
  const $ = id => document.getElementById(id);
  const modes = [
    ['Grand Prix', 'mode_gp', 'Four races for a cup, against seven computer drivers.'],
    ['Time trials', 'mode_tt', 'You against the clock, with your lap times and a ghost to chase.'],
    ['VS', 'mode_vs', 'Single races by your own rules: class, course and how hard the rivals are.'],
    ['Battle', 'mode_battle', 'Pop balloons or collect shines in the arenas.'],
    ['Missions', 'mode_missions', 'Short challenges, level by level, with a boss at the end of each.'],
    ['Multiplayer', 'mp_quick', 'Nearby over ad hoc, or online through a lobby server that anyone can run. In PPSSPP only for now: a real PSP doesn\'t connect yet.']
  ];
  const pick = i => {
    const [name, art, text] = modes[i];
    $('mode-name').textContent = name; $('mode-text').textContent = text; $('mode-art').src = 'art/' + art + '.webp';
    [...$('mode-list').querySelectorAll('button')].forEach((b, k) => b.setAttribute('aria-pressed', k === i));
  };
  $('mode-list').append(...modes.map(([name], i) => {
    const li = document.createElement('li'), b = document.createElement('button');
    b.type = 'button'; b.className = 'pill'; b.textContent = name; b.onclick = b.onfocus = b.onpointerenter = () => pick(i);
    li.append(b); return li;
  }));
  pick(0);
})();
