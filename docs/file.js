// What the case file shows during a build: a report whose blacked-out words are uncovered as the build goes on.
// It only shows what the build reports; nothing here changes the build.
const CaseFile = (() => {
  const TEXT = [ // [words] are blacked out at first
    'Our agents found a [kart racer] running on a console with [one screen]. The game needs [two]. Asked how this was possible, the suspect said: [“I ported it.”]',
    'It is not [an emulator]. The game’s own program is [translated to C] and compiled [for the PSP]. The picture is [wider than the original]. All [32 tracks] are in it. Every agent has [a favourite].',
    'Profit: [zero]. Losses: [also zero]. Motive: [likes the game].',
    'Agent 7 signed the console out for [20 minutes]. That was [nine days] ago. We sent [forty lawyers] to bring it back. [None of them came back.]',
    'Recommendation: [build it].'
  ];
  const box = document.getElementById('report');
  for (const line of TEXT) {
    const p = document.createElement('p');
    line.split(/\[(.+?)\]/).forEach((part, k) => {
      if (k % 2 === 0) return p.append(part);
      part.split(' ').forEach((word, n) => { if (n) p.append(' '); const i = document.createElement('i'); i.textContent = word; p.append(i); });
    });
    box.append(p);
  }
  const words = [...box.querySelectorAll('i')];
  return { uncover(part) { const n = Math.floor(part * words.length + 1e-6); words.forEach((w, i) => w.classList.toggle('open', i < n)); } };
})();
