// The recompiler (Python) on the player's dump: the program's ARM code in, C files out.
import { loadPyodide } from './pyodide/pyodide.mjs';
self.onmessage = async ({ data }) => {
  try {
    const py = await loadPyodide({ indexURL: new URL('pyodide/', import.meta.url).href, stdout: () => self.postMessage({ note: 1 }) });
    py.FS.mkdirTree('/w/recomp'); py.FS.mkdirTree('/w/x');
    for (const [k, v] of Object.entries(data.py)) py.FS.writeFile('/w/' + k, v);
    py.FS.writeFile('/w/dump.nds', data.rom);
    self.postMessage({ note: 1 });
    await py.runPythonAsync(`
import os, sys, runpy, gc
gc.disable()
os.environ.update(RECOMP_NATIVE="1", RECOMP_INLINE_MAX="6")
sys.path.insert(0, "/w/recomp")
sys.argv = ["rom.py", "/w/dump.nds", "/w/x", "--code"]
runpy.run_path("/w/recomp/rom.py", run_name="__main__")
sys.argv = ["recomp.py", "/w/x/code", "/w/gen", "--seeds", "/w/recomp/seeds.csv", "--hot", "/w/recomp/hot.txt"]
runpy.run_path("/w/recomp/recomp.py", run_name="__main__")
`);
    const out = {}, move = [];
    for (const n of py.FS.readdir('/w/gen')) if (/\.[ch]$/.test(n)) { out[n] = py.FS.readFile('/w/gen/' + n).slice(); move.push(out[n].buffer); }
    self.postMessage({ result: out }, move);
  } catch (e) {
    self.postMessage({ error: 'Translating: ' + String(e && e.message || e).trim().split('\n').slice(-2).join(' ') });
  }
};
