(() => {
  const $ = id => document.getElementById(id);
  const input = $('dump'), progress = $('progress'), status = $('status'), cancel = $('cancel'), result = $('result'), save = $('save');
  let builder = null, url = null;

  function idle() { builder = null; input.disabled = false; cancel.hidden = true; progress.hidden = true; }
  function show(title, text) { $('title').textContent = title; $('text').textContent = text; result.hidden = false; }
  function clear() { result.hidden = true; save.hidden = true; if (url) URL.revokeObjectURL(url); url = null; }
  function refuse(title, text) { status.textContent = 'Nothing was built.'; show(title, text); input.value = ''; }

  const ready = typeof WebAssembly === 'object' && typeof Worker === 'function' && window.crypto && crypto.subtle && typeof DecompressionStream === 'function';
  if (!ready || typeof PK === 'undefined') {
    status.textContent = 'This browser cannot run the builder. Try a recent Chrome, Edge, Firefox or Safari on a computer.';
    return;
  }
  status.textContent = 'No file chosen.';
  input.disabled = false;

  // The dump, checked; a trimmed one gets its FF padding back.
  async function readDump(file) {
    if (file.size > PK.dumpBytes || file.size < 0x100000) return null;
    const rom = new Uint8Array(PK.dumpBytes).fill(0xFF);
    rom.set(new Uint8Array(await file.arrayBuffer()));
    return await hex('SHA-1', rom) === PK.dump ? rom : null;
  }

  input.addEventListener('change', async () => {
    const file = input.files[0];
    if (!file || builder) return;
    clear();
    input.disabled = true;
    status.textContent = 'Checking your dump…';
    let rom;
    try { rom = await readDump(file); } catch (e) { idle(); return refuse('The file could not be read', 'Copy it to this device and choose it again.'); }
    if (!rom) {
      idle();
      return refuse('This dump is not supported', /\.(zip|7z|rar)$/i.test(file.name) ? 'Unpack the archive first and choose the .nds file.' : 'Use an unmodified dump of the first USA release (AMCE, version 0). Other regions and patched files don’t work.');
    }
    builder = new Builder((percent, text) => { progress.value = percent; status.textContent = text; });
    const mine = builder, started = performance.now();
    cancel.hidden = false; progress.hidden = false; progress.value = 0;
    try {
      const zipFile = await mine.run(rom);
      url = URL.createObjectURL(zipFile);
      save.href = url; save.download = 'PortableKart.zip'; save.hidden = false;
      status.textContent = 'Built and checked in ' + Math.max(1, Math.round((performance.now() - started) / 60000)) + ' min.';
      show('Your PortableKart is ready', 'Save it, unzip it and copy the PSP folder to your memory card.');
    } catch (e) {
      mine.stop();
      if (e.name === 'AbortError') status.textContent = 'Cancelled. Choose your dump to start again.';
      else refuse('The build stopped', (e.message || 'Unknown error') + ' If it happens again, close other tabs or try another browser.');
    }
    idle();
    input.value = '';
  });
  cancel.addEventListener('click', () => { if (builder) builder.stop(); });
  window.addEventListener('beforeunload', e => { if (builder) e.preventDefault(); });
})();
