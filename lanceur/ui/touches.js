/* [touches-0110] Clavier et souris (GitHub #8) : chaque action du jeu, deux touches au choix. Ecrit donnees\touches\touches.ini, que le
   module de l'image lit au lancement (InputMapping.cpp), et redessine les icones de touches que le jeu affiche.
   Une touche est nommee par sa PLACE sur le clavier (noms de SDL) ; l'etiquette suit la langue du clavier. */
(function () {
  'use strict';
  /* action du moteur, libelle, bouton PlayStation, touches d'origine, icones du jeu qui la montrent */
  var A = [
    ['LeftStickUp', 'Avancer', '', ['KEY:W']], ['LeftStickDown', 'Reculer', '', ['KEY:S']],
    ['LeftStickLeft', 'Aller à gauche', '', ['KEY:A']], ['LeftStickRight', 'Aller à droite', '', ['KEY:D']],
    ['Cross', 'Agir, valider', '✕', ['KEY:Space', 'KEY:Return'], ['ps4_button_cross']],
    ['Circle', 'Rouler, courir, retour', '○', ['KEY:C'], ['ps4_button_circle']],
    ['R1', 'Attaque', 'R1', ['KEY:E', 'KEY:Left Alt'], ['ps4_r1']],
    ['R2', 'Attaque forte', 'R2', ['MOUSE:RIGHT'], ['ps4_r2']],
    ['L1', 'Garde', 'L1', ['KEY:Q'], ['ps4_l1']],
    ['L2', 'Parade, main gauche', 'L2', ['KEY:R', 'MOUSE:X1'], ['ps4_l2']],
    ['Square', 'Utiliser l’objet', '□', ['MOUSE:LEFT'], ['ps4_button_square']],
    ['Triangle', 'Arme à deux mains', '△', ['KEY:I'], ['ps4_button_triangle']],
    ['R3', 'Verrouiller la cible', 'R3', ['MOUSE:MIDDLE', 'KEY:Left Ctrl'], ['ps4_r3']],
    ['L3', 'Bouton L3', 'L3', ['KEY:Left Shift', 'KEY:Right Shift'], ['ps4_l3']],
    ['Up', 'Sort suivant', '▲', ['KEY:Up', 'WHEEL:UP'], ['ps4_dpad_u']],
    ['Down', 'Objet suivant', '▼', ['KEY:Down', 'WHEEL:DOWN'], ['ps4_dpad_d']],
    ['Left', 'Arme de gauche', '◀', ['KEY:Left'], ['ps4_dpad_l']],
    ['Right', 'Arme de droite', '▶', ['KEY:Right'], ['ps4_dpad_r']],
    ['Options', 'Menu', 'OPTIONS', ['KEY:Escape'], ['ps4_options']],
    ['TouchLeft', 'Pavé tactile, gauche', '', ['KEY:Backspace'], ['ps4_touchpad_left']],
    ['TouchRight', 'Pavé tactile, droite', '', ['KEY:Tab'], ['ps4_touchpad', 'ps4_touchpad_right', 'ps4_touchpad_swipe']],
    ['ToggleMouse', 'Caméra à la souris', '', ['KEY:F7']]
  ];
  var CODES = { Enter: 'Return', Escape: 'Escape', Space: 'Space', Backspace: 'Backspace', Tab: 'Tab', Minus: '-', Equal: '=', BracketLeft: '[', BracketRight: ']',
    Backslash: '\\', Semicolon: ';', Quote: "'", Backquote: '`', Comma: ',', Period: '.', Slash: '/', CapsLock: 'CapsLock', Insert: 'Insert', Home: 'Home', PageUp: 'PageUp',
    Delete: 'Delete', End: 'End', PageDown: 'PageDown', ArrowRight: 'Right', ArrowLeft: 'Left', ArrowDown: 'Down', ArrowUp: 'Up', NumpadDivide: 'Keypad /',
    NumpadMultiply: 'Keypad *', NumpadSubtract: 'Keypad -', NumpadAdd: 'Keypad +', NumpadEnter: 'Keypad Enter', NumpadDecimal: 'Keypad .',
    ControlLeft: 'Left Ctrl', ControlRight: 'Right Ctrl', ShiftLeft: 'Left Shift', ShiftRight: 'Right Shift', AltLeft: 'Left Alt', AltRight: 'Right Alt' };
  var NOMS = { Return: '↵', Escape: 'Esc', Space: 'Space', Backspace: '⌫', Tab: 'Tab', CapsLock: 'Caps', Insert: 'Ins', Home: 'Home', PageUp: 'PgUp', Delete: 'Del', End: 'End', PageDown: 'PgDn',
    Right: '▶', Left: '◀', Down: '▼', Up: '▲', 'Left Ctrl': 'Ctrl', 'Right Ctrl': 'Ctrl R', 'Left Shift': 'Shift', 'Right Shift': 'Shift R', 'Left Alt': 'Alt', 'Right Alt': 'Alt R' };
  var SOURIS = ['LEFT', 'MIDDLE', 'RIGHT', 'X1', 'X2'];
  var PLAN = null, OUVERT = false, RESTE = '';   /* PLAN : place de la touche -> lettre de ce clavier */

  function nomDe(e) {
    var c = e.code || '';
    if (/^Key[A-Z]$/.test(c)) return c.slice(3);
    if (/^Digit\d$/.test(c)) return c.slice(5);
    if (/^Numpad\d$/.test(c)) return 'Keypad ' + c.slice(6);
    return CODES[c] || null;
  }
  function codeDe(n) {
    if (/^[A-Z]$/.test(n)) return 'Key' + n;
    if (/^\d$/.test(n)) return 'Digit' + n;
    for (var k in CODES) if (CODES[k] === n) return k;
    return null;
  }
  function etiquette(s, T) {
    var i = s.indexOf(':'), t = s.slice(0, i), v = s.slice(i + 1);
    if (t === 'MOUSE') return { LEFT: T('Clic gauche'), RIGHT: T('Clic droit'), MIDDLE: T('Clic molette'), X1: T('Souris 4'), X2: T('Souris 5') }[v] || v;
    if (t === 'WHEEL') return v === 'UP' ? T('Molette haut') : T('Molette bas');
    if (NOMS[v]) return NOMS[v];
    if (/^Keypad /.test(v)) return 'Num ' + (v === 'Keypad Enter' ? '↵' : v.slice(7));
    var l = PLAN && !/^\d$/.test(v) && codeDe(v) && PLAN.get(codeDe(v));
    return (l || v).toUpperCase();
  }
  function origine() { var o = {}; A.forEach(function (a) { o[a[0]] = a[3].slice(); }); return o; }
  function pareil(x, y) { return x.join('|') === y.join('|'); }

  function lire(texte) {
    var o = origine(), vu = {};
    String(texte || '').split(/\r?\n/).forEach(function (l) {
      var m = /^\s*([A-Za-z0-9]+)\s*=\s*((?:KEY|MOUSE|WHEEL):.+?)\s*$/.exec(l);
      if (!m || !o[m[1]]) return;
      if (!vu[m[1]]) { vu[m[1]] = 1; o[m[1]] = []; }
      if (o[m[1]].length < 2) o[m[1]].push(m[2]);
    });
    return o;
  }
  /* [touches-f1] ce que cette page ne montre pas (boutons de manette changes dans F1, zones mortes) : garde tel quel */
  function autres(texte) {
    return String(texte || '').replace(/^\uFEFF/, '').split(/\r?\n/).filter(function (l) {
      if (!/^\s*[^#;\s][^=]*=/.test(l)) return false;
      var m = /^\s*([A-Za-z0-9]+)\s*=\s*(?:KEY|MOUSE|WHEEL):/.exec(l); return !m || !origine()[m[1]];
    }).map(function (l) { return l.trim() + '\r\n'; }).join('');
  }
  function ecrire(o) {
    var L = ['# Archstone : clavier et souris. Fait par le lanceur (Parametres > Clavier et souris).', '# Made by the launcher (Settings > Keyboard and mouse).'];
    /* toutes les actions : une touche prise a une autre ne doit pas lui rester d'origine */
    A.forEach(function (a) { o[a[0]].forEach(function (s) { L.push(a[0] + ' = ' + s); }); });
    return L.join('\r\n') + '\r\n';
  }

  /* ------------------------------------------------ icones du jeu, 128 x 128, comme celles d'origine */
  function dessiner(c, s, T, texte) {
    var g = c.getContext('2d'); g.clearRect(0, 0, 128, 128);
    var souris = /^(MOUSE|WHEEL):/.test(s), clair = '#e8e4da', noir = '#1c2027';
    if (souris) {
      var v = s.slice(6), x0 = 30, y0 = 12, w = 68, h = 104, r = 34;
      var corps = function () { g.beginPath(); g.moveTo(x0, y0 + r); g.arcTo(x0, y0, x0 + r, y0, r); g.arcTo(x0 + w, y0, x0 + w, y0 + r, r); g.lineTo(x0 + w, y0 + h - r);
        g.arcTo(x0 + w, y0 + h, x0 + r, y0 + h, r); g.arcTo(x0, y0 + h, x0, y0 + h - r, r); g.closePath(); };
      g.save(); corps(); g.fillStyle = noir; g.fill(); g.clip(); g.fillStyle = '#f6f3ea';
      if (v === 'LEFT') g.fillRect(x0, y0, w / 2, 46); if (v === 'RIGHT') g.fillRect(x0 + w / 2, y0, w / 2, 46); g.restore();
      g.strokeStyle = clair; g.lineWidth = 4; corps(); g.stroke(); g.beginPath(); g.moveTo(x0, y0 + 46); g.lineTo(x0 + w, y0 + 46); g.moveTo(64, y0); g.lineTo(64, y0 + 46); g.lineWidth = 3; g.stroke();
      g.beginPath(); g.rect(58, y0 + 14, 12, 22); g.fillStyle = v === 'MIDDLE' || v === 'UP' || v === 'DOWN' ? '#f6f3ea' : noir; g.fill(); g.lineWidth = 3; g.stroke();
      if (v === 'UP' || v === 'DOWN') { var y = 84, d = v === 'UP' ? -1 : 1; g.beginPath(); g.moveTo(50, y - 8 * d); g.lineTo(78, y - 8 * d); g.lineTo(64, y + 12 * d); g.closePath(); g.fillStyle = '#f6f3ea'; g.fill(); }
      if (v === 'X1' || v === 'X2') { g.fillStyle = '#f6f3ea'; g.font = '700 34px "Segoe UI", sans-serif'; g.textAlign = 'center'; g.textBaseline = 'middle'; g.fillText(v === 'X1' ? '4' : '5', 64, 87); }
      return;
    }
    var t = texte || etiquette(s, T), long = t.length > 1, x = long ? 9 : 16, lw = 128 - 2 * x;
    g.beginPath(); g.roundRect(x, 20, lw, 92, 12); g.fillStyle = 'rgba(0,0,0,.45)'; g.fill();
    g.beginPath(); g.roundRect(x, 17, lw, 91, 12); g.fillStyle = noir; g.fill(); g.lineWidth = 4; g.strokeStyle = clair; g.stroke();
    var taille = long ? 34 : 54; g.fillStyle = '#f6f3ea'; g.textAlign = 'center'; g.textBaseline = 'middle';
    do { g.font = '700 ' + taille + 'px "Segoe UI", "Open Sans", sans-serif'; } while (g.measureText(t).width > lw - 14 && --taille > 12);
    g.fillText(t, 64, 64);
  }
  function icone(s, T, texte) {
    var c = document.createElement('canvas'); c.width = c.height = 128; dessiner(c, s, T, texte);
    var d = c.getContext('2d').getImageData(0, 0, 128, 128).data, b = '';
    for (var i = 0; i < d.length; i += 4096) b += String.fromCharCode.apply(null, d.subarray(i, i + 4096));
    return btoa(b);
  }
  function icones(o, T) {
    var R = {};
    A.forEach(function (a) { if (a[4] && o[a[0]].length) a[4].forEach(function (n) { R[n] = icone(o[a[0]][0], T); }); });
    var m = ['LeftStickUp', 'LeftStickLeft', 'LeftStickDown', 'LeftStickRight'].map(function (n) { return etiquette(o[n][0], T); });
    if (m.every(function (x) { return x.length === 1; })) R.ps4_stick_l = icone('KEY:', T, m.join(''));
    return R;
  }
  function planDuClavier() {
    return navigator.keyboard && navigator.keyboard.getLayoutMap ? navigator.keyboard.getLayoutMap().catch(function () { return null; }) : Promise.resolve(null);
  }
  function signature() { return PLAN ? ['KeyQ', 'KeyW', 'KeyA', 'KeyM', 'KeyY', 'KeyZ', 'Semicolon'].map(function (c) { return PLAN.get(c) || ''; }).join('') : ''; }
  /* Au demarrage du lanceur : sur un clavier francais, le jeu doit montrer ZQSD et A, pas WASD et Q. Rien a faire sur un clavier americain
     sans touches changees ; refait seulement si le clavier a change depuis la derniere fois. */
  function accorder(call, T) {
    planDuClavier().then(function (p) {
      PLAN = p; if (!p) return;
      call('touchesLire').then(function (r) {
        var s = signature(); if (!r || !r.ok || r.plan === s || (!r.plan && !r.texte && s === 'qwamyz;')) return;
        var o = lire(r.texte); call('touchesEcrire', { texte: r.texte || '', icones: icones(o, T), plan: s });
      });
    });
  }

  /* ------------------------------------------------------------------------------------ la page */
  function ouvrir(call, T, fini) {
    if (OUVERT) return; OUVERT = true;
    Promise.all([call('touchesLire'), planDuClavier()]).then(function (r) { PLAN = r[1]; RESTE = autres(r[0] && r[0].ok ? r[0].texte : ''); montrer(r[0] && r[0].ok ? lire(r[0].texte) : origine()); });

    function montrer(o) {
      var depart = JSON.stringify(o), attend = null, molette = 0;
      var f = document.createElement('div'); f.id = 'ar-touches'; f.setAttribute('role', 'dialog'); f.setAttribute('aria-modal', 'true');
      f.innerHTML = '<div class="tc-b"><h2></h2><p class="tc-a"></p><div class="tc-g"></div><div class="tc-p"><span class="tc-m" role="status"></span><button type="button" class="tc-o"></button><button type="button" class="tc-x"></button><button type="button" class="tc-s"></button></div></div>';
      var q = function (s) { return f.querySelector(s); };
      q('h2').textContent = T('Clavier et souris'); q('.tc-o').textContent = T('Touches d’origine'); q('.tc-x').textContent = T('Annuler'); q('.tc-s').textContent = T('Enregistrer');
      var aide = T('Clique sur une case, puis appuie sur la touche, le bouton de souris ou tourne la molette. Échap annule.'), mot = function (t, mal) { q('.tc-m').textContent = t || ''; q('.tc-m').className = 'tc-m' + (mal ? ' mal' : ''); };
      q('.tc-a').textContent = aide;
      function peindre() {
        var g = q('.tc-g'); g.textContent = '';
        A.forEach(function (a) {
          var l = document.createElement('div'); l.className = 'tc-l';
          var n = document.createElement('span'); n.className = 'tc-n'; n.textContent = T(a[1]); l.appendChild(n);
          var b = document.createElement('i'); b.textContent = a[2]; l.appendChild(b);
          for (var k = 0; k < 2; k++) (function (k) {
            var c = document.createElement('button'), s = o[a[0]][k]; c.type = 'button'; c.className = 'tc-t' + (s ? '' : ' vide'); c.textContent = s ? etiquette(s, T) : '+';
            c.setAttribute('aria-label', T(a[1]) + ', ' + (k + 1)); c.dataset.a = a[0]; c.dataset.k = k;
            c.addEventListener('click', function (e) { if (attend) return; e.preventDefault(); attendre(a, k, c); }); l.appendChild(c);
          })(k);
          g.appendChild(l);
        });
      }
      function attendre(a, k, c) { attend = { a: a, k: k, c: c, t: performance.now() }; c.classList.add('ecoute'); c.textContent = '…'; mot(''); }
      function lacher() { attend = null; peindre(); }
      function poser(s) {
        var w = attend, moi = w.a[0], vieux = o[moi][w.k];
        if (s === vieux) { lacher(); return; }
        var j = o[moi].indexOf(s); if (j >= 0) { o[moi].splice(j, 1); if (vieux) { o[moi][o[moi].indexOf(vieux)] = s; o[moi].push(vieux); } else o[moi].push(s); lacher(); return; }
        var pris = null; A.forEach(function (a) { if (o[a[0]].indexOf(s) >= 0) pris = a; });
        if (pris) {   /* deja prise : l'autre action recoit l'ancienne touche ; elle n'en perd une que s'il lui en reste */
          var L = o[pris[0]], p = L.indexOf(s);
          var peut = vieux && !(/^WHEEL:/.test(vieux) && /^(LeftStick|ToggleMouse|Touch)/.test(pris[0]));   /* la molette sur un deplacement : le moteur refuserait tout le fichier */
          if (peut) L[p] = vieux; else if (L.length > 1) L.splice(p, 1); else { mot(T('Cette touche sert déjà à : {x}. Change celle-là d’abord.', { x: T(pris[1]) }), true); lacher(); return; }
          mot(peut ? T('Échangée avec : {x}', { x: T(pris[1]) }) : T('Retirée de : {x}', { x: T(pris[1]) }));
        }
        if (vieux) o[moi][w.k] = s; else o[moi].push(s);
        lacher();
      }
      var clavier = function (e) {
        if (!attend) { if (e.key === 'Escape') { e.preventDefault(); e.stopPropagation(); fermer(); } return; }
        e.preventDefault(); e.stopPropagation(); if (e.repeat) return;
        if (e.code === 'Escape' && attend.a[0] !== 'Options') { lacher(); return; }
        if (/^F\d+$/.test(e.code) && !(e.code === 'F7' && attend.a[0] === 'ToggleMouse')) { mot(T('Les touches F1 à F12 servent à Archstone.'), true); return; }
        var n = e.code === 'F7' ? 'F7' : nomDe(e); if (!n) { mot(T('Cette touche ne peut pas être utilisée.'), true); return; }
        poser('KEY:' + n);
      };
      var clic = function (e) {
        if (!attend || performance.now() - attend.t < 120) return;
        e.preventDefault(); e.stopPropagation(); poser('MOUSE:' + SOURIS[e.button]); molette = performance.now();
      };
      var apres = function (e) { if (performance.now() - molette < 500) { e.preventDefault(); e.stopPropagation(); } };   /* le clic qui vient d'etre pose n'appuie sur rien */
      var roue = function (e) {
        if (!attend) return; e.preventDefault(); e.stopPropagation(); if (!e.deltaY) return;
        if (/^(LeftStick|ToggleMouse|Touch)/.test(attend.a[0])) { mot(T('Cette touche ne peut pas être utilisée.'), true); return; }
        poser('WHEEL:' + (e.deltaY < 0 ? 'UP' : 'DOWN'));
      };
      var E = [['keydown', clavier], ['mousedown', clic], ['click', apres], ['auxclick', apres], ['contextmenu', function (e) { e.preventDefault(); }], ['wheel', roue]];
      E.forEach(function (x) { window.addEventListener(x[0], x[1], { capture: true, passive: false }); });
      function fermer() { E.forEach(function (x) { window.removeEventListener(x[0], x[1], { capture: true }); }); f.remove(); OUVERT = false; }
      q('.tc-x').addEventListener('click', fermer);
      q('.tc-o').addEventListener('click', function () { o = origine(); mot(''); peindre(); });
      q('.tc-s').addEventListener('click', function () {
        if (JSON.stringify(o) === depart) { fermer(); return; }
        var neuf = !A.every(function (a) { return pareil(o[a[0]], a[3]); });
        var s = signature(), autre = s && s !== 'qwamyz;';
        call('touchesEcrire', { texte: (neuf ? ecrire(o) : '') + RESTE, icones: neuf || autre ? icones(o, T) : {}, plan: s }).then(function (r) {
          if (r && r.ok) { fermer(); if (fini) fini(T('Enregistré. Appliqué au prochain lancement.')); } else mot(T('Pas enregistré : {r}', { r: (r && r.error) || '' }), true);
        });
      });
      peindre(); document.body.appendChild(f); q('.tc-x').focus();
    }
  }
  window.ArchstoneTouches = { ouvrir: ouvrir, accorder: accorder, _lire: lire, _ecrire: ecrire, _autres: autres, _origine: origine, _dessiner: dessiner, _actions: A };
})();
