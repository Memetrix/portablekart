(() => {
  const $ = id => document.getElementById(id);
  const screen = $('screen'), input = $('dump'), progress = $('progress'), status = $('status'), cancel = $('cancel'), result = $('result'), save = $('save');
  const STAGES = ['Get the tools', 'Translate', 'Compile', 'Link and check'];
  let builder = null, url = null, clock = 0, started = 0, stage = -1, from = 0;

  const pad = (n, k) => String(n).padStart(k, '0');
  const stamp = ms => Math.floor(ms / 60000) + ':' + pad(Math.floor(ms / 1000) % 60, 2) + '.' + pad(Math.floor(ms % 1000), 3);

  function state(name) { screen.dataset.state = name; }
  // The verdict is stamped on the sheet.
  function show(title, text, verdict) {
    $('title').textContent = title; $('text').textContent = text; $('verdict').src = 'art/stamp-' + verdict + '.webp';
    result.hidden = false; screen.classList.remove('hit'); void screen.offsetWidth; screen.classList.add('hit'); state('end');
  }
  function idle() { builder = null; clearInterval(clock); input.disabled = false; input.value = ''; cancel.hidden = true; progress.hidden = true; $('down').hidden = false; }
  function clear() { result.hidden = true; save.hidden = true; $('times').tBodies[0].replaceChildren(); if (url) URL.revokeObjectURL(url); url = null; }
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
    started = performance.now(); stage = -1;
    for (const name of STAGES) row(name, '');
    state('work');
    cancel.hidden = false; progress.hidden = false; $('down').hidden = true;
    clock = setInterval(() => { $('clock').textContent = stamp(performance.now() - started); }, 67);
    report(0, 'Getting ready…');
    try {
      const zipFile = await mine.run(rom), total = performance.now() - started;
      split();
      url = URL.createObjectURL(zipFile);
      save.href = url; save.download = 'PortableKart.zip'; save.hidden = false;
      row('Total', stamp(total)).className = 'sum';
      status.textContent = 'Built in ' + stamp(total).slice(0, -2);
      show('Your PortableKart is ready', 'Save it, unzip it and copy the PSP folder to your memory card.', 'released');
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
})();
