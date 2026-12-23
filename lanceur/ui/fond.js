/* Archstone - ui/fond.js (22/12) : braises de la maquette validee par Fate.
   Une seule toile, 60 images par seconde au plus. S'arrete des que le jeu tourne, que la
   fenetre est reduite ou qu'elle n'a plus le focus depuis 20 s : rien ne doit prendre au jeu. */
(function () {
  'use strict';
  function start() {
    var st = document.getElementById('archstone-stage'), f = document.getElementById('ar-fond');
    if (!st || !f) return;
    var cv = f.querySelector('canvas'), c = cv.getContext('2d');
    var calme = window.matchMedia && matchMedia('(prefers-reduced-motion:reduce)').matches;
    var P = [], i, pr = 0, perdu = 0, X = 920, F = 1, V = 1;
    for (i = 0; i < 46; i++) P.push({ x: Math.random(), y: Math.random(), v: .03 + Math.random() * .06, r: .8 + Math.random() * 1.7, p: Math.random() * 6 });
    /* halo dessine une fois : un drawImage coute moins que deux arcs par braise */
    var h = document.createElement('canvas'); h.width = h.height = 64;
    var g = h.getContext('2d'), d = g.createRadialGradient(32, 32, 0, 32, 32, 32);
    d.addColorStop(0, '#fff0c0'); d.addColorStop(.16, '#ffc46a'); d.addColorStop(.30, 'rgba(240,140,50,.42)'); d.addColorStop(1, 'rgba(240,120,40,0)');
    g.fillStyle = d; g.fillRect(0, 0, 64, 64);
    function arrete() {
      return document.hidden || st.getAttribute('data-lance') === 'running' || (perdu && performance.now() - perdu > 20000);
    }
    function pas(t) {
      requestAnimationFrame(pas);
      if (t - pr < 15.5) return;
      var pause = arrete();
      if (f.classList.contains('pause') !== pause) f.classList.toggle('pause', pause);
      var dt = Math.min(.05, (t - pr) / 1000); pr = t;
      if (pause) return;
      var lance = st.getAttribute('data-lance') === 'starting', e = st.getAttribute('data-ecran') || 'Main', k = 1 - Math.exp(-dt / .35);
      X += ((lance ? 640 : 920) - X) * k; F += ((lance ? 1 : (e === 'Main' ? 1 : .35)) - F) * k; V += ((lance ? 2.2 : 1) - V) * k;
      c.clearRect(0, 0, 1280, 800);
      for (var i = 0; i < P.length; i++) {
        var q = P[i]; q.y -= q.v * V * dt; if (q.y < 0) { q.y = 1; q.x = Math.random(); }
        var a = Math.sin(q.y * 3.14) * (.62 + .38 * Math.sin(t / 500 + q.p * 3)); if (a <= 0) continue;
        var s = q.r * 11; c.globalAlpha = a * F;
        c.drawImage(h, X - 330 + q.x * 660 + Math.sin(t / 1400 + q.p) * 16 - s / 2, q.y * 740 - s / 2, s, s);
      }
      c.globalAlpha = 1;
    }
    window.addEventListener('blur', function () { perdu = performance.now(); });
    window.addEventListener('focus', function () { perdu = 0; });
    if (!calme) requestAnimationFrame(pas);
  }
  if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', start); else start();
})();
