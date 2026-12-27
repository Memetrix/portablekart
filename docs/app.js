(() => {
  const $ = id => document.getElementById(id);
  const screen = $('screen'), input = $('dump'), progress = $('progress'), status = $('status'), cancel = $('cancel'), result = $('result'), save = $('save'), put = $('put');
  const STAGES = ['Get the tools', 'Translate', 'Compile', 'Link and check'];
  let builder = null, files = null, game = null, putting = false, url = null, clock = 0, started = 0, stage = -1, from = 0;

  // The screen stays on during a build: a phone that locks itself stops the page.
  let awake = null;
  function stayAwake() { if (builder && navigator.wakeLock && !document.hidden) navigator.wakeLock.request('screen').then(l => { if (builder) awake = l; else l.release(); }, () => {}); }
  function maySleep() { if (awake) awake.release().catch(() => {}); awake = null; }
  document.addEventListener('visibilitychange', stayAwake);

  const pad = (n, k) => String(n).padStart(k, '0');
  const stamp = ms => Math.floor(ms / 60000) + ':' + pad(Math.floor(ms / 1000) % 60, 2) + '.' + pad(Math.floor(ms % 1000), 3);

  function state(name) { screen.dataset.state = name; }
  // The verdict is stamped on the sheet.
  function show(title, text, verdict) {
    $('title').textContent = title; $('text').textContent = text; $('verdict').src = 'art/stamp-' + verdict + '.webp';
    result.hidden = false; screen.classList.remove('hit'); void screen.offsetWidth; screen.classList.add('hit'); state('end');
  }
  function idle() { builder = null; maySleep(); clearInterval(clock); input.disabled = false; input.value = ''; cancel.hidden = true; progress.hidden = true; $('down').hidden = false; }
  function clear() { result.hidden = true; save.hidden = put.hidden = true; files = null; $('times').tBodies[0].replaceChildren(); if (url) URL.revokeObjectURL(url); url = null; }
  function menu(text) { clear(); state('menu'); status.textContent = text; }
  function refuse(title, text) { $('times').tBodies[0].replaceChildren(); status.textContent = 'Nothing was built.'; show(title, text, 'denied'); }

  // The build's steps, signed off one by one.
  function row(name, value) { const r = $('times').tBodies[0].insertRow(); r.insertCell().textContent = name; r.insertCell().textContent = value; return r; }
  function split() { if (stage >= 0) $('times').tBodies[0].rows[stage].cells[1].textContent = stamp(performance.now() - from); from = performance.now(); }
  function report(percent, text) {
    progress.value = percent; status.textContent = text; $('percent').textContent = Math.floor(percent);
    const n = percent < 8 ? 0 : percent < 35 ? 1 : percent < 93 ? 2 : 3;
    if (n > stage) { split(); stage = n; }
    CaseFile.uncover(percent / 100);
  }

  const able = typeof WebAssembly === 'object' && typeof Worker === 'function' && window.crypto && crypto.subtle && typeof DecompressionStream === 'function';
  if (!able || typeof PK === 'undefined') {
    status.textContent = 'This browser cannot run the builder. Try a recent Chrome, Edge or Safari on a computer.';
    return;
  }
  status.textContent = 'Ready when you are.';
  input.disabled = false;

  // The dump, checked: which game it is and its bytes; a trimmed one gets its FF padding back.
  async function readDump(file) {
    if (file.size < 0x100000 || !PK.games.some(g => file.size <= g.bytes)) return null;
    const data = new Uint8Array(await file.arrayBuffer());
    for (const g of PK.games) {
      if (data.length > g.bytes) continue;
      const rom = new Uint8Array(g.bytes).fill(0xFF);
      rom.set(data);
      if (await hex('SHA-1', rom) === g.sha1) return { game: g, rom };
    }
    return null;
  }

  async function start(file) {
    if (!file || builder || input.disabled) return;
    clear();
    input.disabled = true;
    status.textContent = 'Checking your dump…';
    let dump;
    try { dump = await readDump(file); } catch (e) { idle(); return refuse('The file could not be read', 'Copy it to this device and choose it again.'); }
    if (!dump) {
      idle();
      return refuse('This dump is not supported', /\.(zip|7z|rar)$/i.test(file.name) ? 'Unpack the archive first and choose the .nds file.' : 'Use an unmodified dump of the first USA release (AMCE, version 0), or that game with CTGP Nitro 1.1.0. Other regions, versions and mods don’t work.');
    }
    game = dump.game;
    builder = new Builder(report);
    const mine = builder;
    started = performance.now(); stage = -1;
    stayAwake();
    for (const name of STAGES) row(name, '');
    state('work');
    cancel.hidden = false; progress.hidden = false; $('down').hidden = true;
    clock = setInterval(() => { $('clock').textContent = stamp(performance.now() - started); }, 67);
    report(0, 'Getting ready…');
    try {
      files = await mine.run(dump.rom, game);
      const total = performance.now() - started;
      split();
      // The folder has its own entry: PPSSPP before 1.20 makes the wrong folder without it and reports "Storage full".
      const HOME = home(game);
      url = URL.createObjectURL(zip([[HOME.join('/') + '/', new Uint8Array(0)], ...files.map(([name, data]) => [HOME.join('/') + '/' + name, data])]));
      save.href = url; save.download = game.zip; save.textContent = 'Save ' + game.zip; save.hidden = false; put.hidden = !window.showDirectoryPicker; save.className = put.hidden ? 'tape' : 'plain';
      row('Total', stamp(total)).className = 'sum';
      status.textContent = 'Built in ' + stamp(total).slice(0, -2);
      show('Your ' + game.name + ' is ready', window.showDirectoryPicker ? 'Connect the PSP by USB, press the button and choose the PSP or its memory card. Or save the ZIP and copy it yourself.' : 'Save it, unzip it and copy the PSP folder to your PSP or its memory card.', 'released');
      idle();
      (put.hidden ? save : put).focus({ preventScroll: true });
    } catch (e) {
      mine.stop();
      idle();
      if (e.name === 'AbortError') menu('Cancelled. Choose your dump to start again.');
      else refuse('The build stopped', (e.message || 'Unknown error') + ' If it happens again, close other tabs or try another browser.');
    }
  }

  // Written straight to the PSP, where the browser can.
  put.addEventListener('click', async () => {
    if (!files || putting) return;
    let root;
    try { root = await showDirectoryPicker({ id: 'psp', mode: 'readwrite' }); } catch (e) {
      if (e.name !== 'AbortError') $('text').textContent = 'The browser did not open that folder. Save the ZIP instead.';
      return;
    }
    putting = put.disabled = $('again').disabled = true;
    progress.hidden = false; $('down').hidden = true;
    try {
      await putOnPsp(root, game, files, (percent, name) => { progress.value = percent; status.textContent = 'Writing ' + name + '… ' + percent + '%'; });
      status.textContent = 'Written to ' + root.name;
      $('text').textContent = 'It is on your PSP. Eject the drive on the computer, then leave USB mode and start ' + game.name + ' from the Game menu.';
    } catch (e) {
      status.textContent = 'Not written.';
      $('text').textContent = e.name === 'NotPsp' ? e.message : e.name === 'QuotaExceededError' ? 'There is not enough space. The game needs about ' + Math.ceil(game.bytes / 1e6 + 6) + ' MB.' : 'The game could not be written. Check the cable and try again, or save the ZIP.';
    }
    putting = put.disabled = $('again').disabled = false;
    progress.hidden = true; $('down').hidden = false;
  });

  input.addEventListener('change', () => start(input.files[0]));
  $('again').addEventListener('click', () => { menu('Ready when you are.'); input.focus({ preventScroll: true }); });
  cancel.addEventListener('click', () => { if (builder) builder.stop(); });
  window.addEventListener('beforeunload', e => { if (builder || putting) e.preventDefault(); });
  // a file dropped anywhere on the page never replaces the page
  let over = 0;
  addEventListener('dragenter', e => { e.preventDefault(); over++; if (!builder) screen.classList.add('drop'); });
  addEventListener('dragleave', () => { if (--over <= 0) { over = 0; screen.classList.remove('drop'); } });
  addEventListener('dragover', e => e.preventDefault());
  addEventListener('drop', e => { e.preventDefault(); over = 0; screen.classList.remove('drop'); if (!builder && !putting && e.dataTransfer.files[0]) { scrollTo(0, 0); start(e.dataTransfer.files[0]); } });
})();
