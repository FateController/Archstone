/* ============================================================================
   Archstone v2.1 - ui/app.js  (la coquille)

   Une seule page (app.html) contient les SEPT ecrans de la maquette. Au
   demarrage, les sept fichiers ui\*.html -- qui restent la reference, ils ne
   sont pas modifies -- sont lus une fois avec fetch(), decoupes, et montes
   chacun dans une <section class="arch-screen">. Ensuite, changer d'ecran ne
   fait plus que basculer des classes CSS :

       - aucune navigation, aucun rechargement de page ;
       - aucune nouvelle fenetre ;
       - aucun rechargement de police (les <link> du <helmet> sont demandes une
         seule fois, au premier chargement) ;
       - fondu + glissement de 180 ms entre deux ecrans (shell.css) ;
       - les composants (this.state) de chaque ecran survivent au changement
         d'ecran : revenir sur Parametres retrouve les onglets laisses ouverts.

   Mesure. Le temps de changement d'ecran est chronometre dans la page :
   performance.now() au clic, puis juste apres la bascule de classes ET la
   lecture forcee de la mise en page (l'ecran est affiche a cet instant), puis a
   la premiere image (requestAnimationFrame) et a la fin du fondu
   (transitionend). Chaque mesure part vers l'hote (methode 'timing') qui
   l'ecrit dans state\uicheck.log.
   ========================================================================= */
(function () {
  'use strict';

  /* Sept ecrans deviennent six : celui de la progression de preparation a ete
     retire. Ce que le moteur prepare se lit dans SA fenetre, pas ici. */
  var PAGES = ['Main', 'Dump', 'Settings', 'Debug', 'InGame', 'About'];
  var TITLES = {
    Main: 'Accueil', Dump: 'Jeu installé', Settings: 'Paramètres',
    Debug: 'Avancé / Diagnostic', InGame: 'En jeu', About: 'À propos'
  };

  var stage, host, bootEl;
  var TEXTS = {};       /* page -> texte du fichier ui\*.html */
  var SECT = {};        /* page -> <section class="arch-screen"> */
  var ROOT = {};        /* page -> div.archstone-root */
  var VIEW = {};        /* page -> vue support.js */
  var MOUNTED = 0;
  var ACTIVE = null;
  var READY = false;
  var BOOT_MS = 0;
  var BOOT_NAV_MS = 0;
  var CLICK_T0 = null;
  var CLICKED = false;
  var SWITCHES = 0;
  var LOG = [];
  var ERRS = [];
  var STYLES_SEEN = {};
  var LEAVING = {};

  function now() { return (window.performance && window.performance.now) ? window.performance.now() : Date.now(); }
  function ms(v) { return Math.round(v * 1000) / 1000; }
  function has(o, k) { return Object.prototype.hasOwnProperty.call(o, k); }

  /* ------------------------------------------------------------- erreurs */

  function recordErr(what) {
    var s = String(what && what.message ? what.message : what);
    if (ERRS.length < 40) ERRS.push(s);
    if (window.console) console.error('[archstone] ' + s);
  }

  window.addEventListener('error', function (e) {
    var s = (e && e.message) ? e.message : 'erreur';
    if (e && e.filename) s += ' (' + String(e.filename).split('/').pop() + ':' + e.lineno + ')';
    if (ERRS.length < 40) ERRS.push(s);
  }, true);
  window.addEventListener('unhandledrejection', function (e) {
    var r = e && e.reason;
    if (ERRS.length < 40) ERRS.push('promesse rejetee: ' + String(r && r.message ? r.message : r));
  });

  /* ------------------------------------------------------- helmet / polices */

  function harvestHelmet(doc) {
    var helmet = doc.querySelector('x-dc > helmet') || doc.querySelector('helmet');
    if (!helmet) return;
    var i, links = helmet.querySelectorAll('link[href]');
    for (i = 0; i < links.length; i++) {
      var href = links[i].getAttribute('href');
      if (!href) continue;
      var esc = href.replace(/\\/g, '\\\\').replace(/"/g, '\\"');
      if (document.querySelector('link[href="' + esc + '"]')) continue;  /* deja chargee */
      document.head.appendChild(document.importNode(links[i], true));
    }
    var styles = helmet.querySelectorAll('style');
    for (i = 0; i < styles.length; i++) {
      var css = styles[i].textContent || '';
      if (!css.replace(/\s+/g, '')) continue;
      if (STYLES_SEEN[css]) continue;
      STYLES_SEEN[css] = 1;
      var st = document.createElement('style');
      st.textContent = css;
      document.head.appendChild(st);
    }
    if (helmet.parentNode) helmet.parentNode.removeChild(helmet);
  }

  /* --------------------------------------------------------------- montage */

  function mount(page) {
    if (VIEW[page]) return VIEW[page];
    var html = TEXTS[page];
    if (!html) return null;

    var doc = new DOMParser().parseFromString(html, 'text/html');
    var dc = doc.querySelector('x-dc');
    if (!dc) throw new Error('<x-dc> absent dans ' + page + '.html');
    harvestHelmet(doc);

    var scriptEl = doc.querySelector('script[type="text/x-dc"][data-dc-script]');
    var props = {}, src = '';
    if (scriptEl) {
      try { props = JSON.parse(scriptEl.getAttribute('data-props') || '{}'); } catch (e) { props = {}; }
      src = scriptEl.textContent || '';
    }

    var sec = document.createElement('section');
    sec.className = 'arch-screen';
    sec.id = 'screen-' + page;
    sec.setAttribute('data-screen', page);
    sec.setAttribute('aria-hidden', 'true');
    sec.setAttribute('aria-label', TITLES[page] || page);

    var root = document.createElement('div');
    root.className = 'archstone-root';
    root.id = 'archstone-root-' + page;
    /* La racine de chaque ecran suit la fenetre (pas de 1280x800 fige : sinon
       le bloc reste colle a gauche quand on agrandit). */
    root.style.cssText = 'width:100%;height:100%;overflow:hidden';

    sec.appendChild(root);
    host.appendChild(sec);
    SECT[page] = sec;
    ROOT[page] = root;

    var view = window.Archstone.createView({
      page: page, html: dc.innerHTML, script: src, props: props, root: root
    });
    VIEW[page] = view;
    view.renderNow();
    MOUNTED++;
    kick();
    return view;
  }

  /* Le pont se charge en asynchrone : on lui repasse la main des qu'il existe,
     pour qu'un ecran monte avant lui ne reste pas sans donnees. */
  function kick() {
    if (!window.ArchstoneBridge || !window.ArchstoneBridge.afterRender) return;
    for (var p in VIEW) {
      if (!has(VIEW, p)) continue;
      try { window.ArchstoneBridge.afterRender(ROOT[p], p, VIEW[p].component); } catch (e) { }
    }
  }

  /* ----------------------------------------------------------- changement */

  function navLinkFor(page) {
    var sec = SECT[page];
    if (!sec) return null;
    var links = sec.querySelectorAll('nav a[href]');
    for (var i = 0; i < links.length; i++) {
      var h = links[i].getAttribute('href') || '';
      if (h.indexOf(page + '.dc.html') === 0 || h.indexOf(page + '.html') === 0) return links[i];
    }
    return null;
  }

  function show(name, opts) {
    opts = opts || {};
    if (PAGES.indexOf(name) < 0) return { ok: false, error: 'ecran inconnu: ' + name };

    var t0 = (CLICK_T0 !== null) ? CLICK_T0 : now();
    var fromClick = CLICK_T0 !== null;
    CLICK_T0 = null; CLICKED = false;

    if (!VIEW[name]) {
      try { mount(name); } catch (e) { recordErr(e); return { ok: false, error: String(e && e.message ? e.message : e) }; }
      if (!VIEW[name]) return { ok: false, error: 'ecran non monte: ' + name };
    }

    var prev = ACTIVE;
    if (prev === name) {
      return { ok: true, screen: name, same: true, syncMs: ms(now() - t0), mounted: MOUNTED, switches: SWITCHES };
    }

    var out = prev ? SECT[prev] : null;
    var inn = SECT[name];
    if (!inn) return { ok: false, error: 'section absente: ' + name };

    if (out) {
      if (LEAVING[prev]) { clearTimeout(LEAVING[prev]); delete LEAVING[prev]; }
      out.classList.remove('is-active');
      out.classList.add('is-leaving');
      out.setAttribute('aria-hidden', 'true');
      LEAVING[prev] = setTimeout(function () {
        var s = SECT[prev];
        if (s) s.classList.remove('is-leaving');
        delete LEAVING[prev];
      }, 200);
    }

    inn.classList.remove('is-leaving');
    if (stage) stage.setAttribute('data-ecran', name);   /* le fond suit l'ecran */
    inn.classList.add('is-active');
    inn.setAttribute('aria-hidden', 'false');

    /* Lecture forcee de la mise en page : a cet instant le nouvel ecran est
       affiche (style calcule + arbre de rendu a jour). C'est ce delai-la que
       l'on mesure, avant la premiere image et avant la fin du fondu. */
    void inn.offsetHeight;

    var sync = now() - t0;
    ACTIVE = name;
    SWITCHES++;

    var rec = {
      n: SWITCHES, screen: name, prev: prev || '-',
      sync: ms(sync), paint: null, fade: null,
      via: fromClick ? 'clic' : 'programme'
    };
    /* Diagnostic : les transitions CSS effectivement creees par la bascule
       (propriete = duree). Permet de prouver que le fondu fait bien 180 ms et
       qu'aucune preference systeme ne l'a reduit a 1 ms. */
    if (inn.getAnimations) {
      try {
        rec.anim = inn.getAnimations().map(function (a) {
          var d = (a.effect && a.effect.getTiming) ? a.effect.getTiming().duration : '?';
          return (a.transitionProperty || a.animationName || '?') + '=' + d;
        }).join(' ');
      } catch (e) { rec.anim = ''; }
    }
    if (!opts.noLog) {
      LOG.push(rec);
      if (LOG.length > 400) LOG.shift();
    }
    if (!opts.silent) measure(rec, t0, inn);

    if (fromClick || opts.focus) {
      var l = navLinkFor(name);
      if (l) { try { l.focus({ preventScroll: true }); } catch (e) { } }
    }

    return {
      ok: true, screen: name, prev: prev || null, syncMs: rec.sync,
      mounted: MOUNTED, switches: SWITCHES, url: location.pathname
    };
  }

  /* Premiere image et fin du fondu, mesures dans la page. */
  function measure(rec, t0, el) {
    var sent = false;

    function send() {
      if (sent) return;
      sent = true;
      if (rec.paint === null) rec.paint = -1;
      if (rec.fade === null) rec.fade = -1;
      if (window.ArchstoneBridge && window.ArchstoneBridge.timing) {
        window.ArchstoneBridge.timing(rec);
      } else if (window.chrome && window.chrome.webview) {
        try { window.chrome.webview.postMessage({ id: 0, method: 'timing', args: rec }); } catch (e) { }
      }
    }
    function maybe() { if (rec.paint !== null && rec.fade !== null) send(); }

    function onEnd(ev) {
      if (ev && ev.target !== el) return;
      if (ev && ev.propertyName && ev.propertyName !== 'opacity') return;
      el.removeEventListener('transitionend', onEnd);
      if (rec.fade === null) rec.fade = ms(now() - t0);
      maybe();
    }
    el.addEventListener('transitionend', onEnd);

    if (window.requestAnimationFrame) {
      window.requestAnimationFrame(function () {
        if (rec.paint === null) rec.paint = ms(now() - t0);
        maybe();
      });
    }
    setTimeout(function () { send(); }, 600);   /* filet de securite */
  }


  /* ------------------------------------------------- geometries (mesures) --

     Rend les rectangles des elements qui portent la structure de l'ecran
     affiche. Le test de redimensionnement (archstone.ps1 -PerfTest) compare ces
     rectangles entre deux tailles et entre deux passages sur le meme ecran :
     une valeur qui "saute" se voit ici, pas a l'oeil. Aucune ecriture. */
  function rects(label) {
    var sec = ACTIVE ? SECT[ACTIVE] : null;
    var root = ACTIVE ? ROOT[ACTIVE] : null;
    function R(el) {
      if (!el) return null;
      var r = el.getBoundingClientRect();
      return { x: Math.round(r.left), y: Math.round(r.top), w: Math.round(r.width), h: Math.round(r.height) };
    }
    var els = [];
    function add(key, el) { els.push({ k: key, r: R(el) }); }
    add('barre', document.getElementById('archstone-winbar'));
    add('nav', sec ? sec.querySelector('nav') : null);
    add('main', sec ? (sec.querySelector('main') || (root && root.children[1]) || null) : null);
    add('titre', sec ? sec.querySelector('h1') : null);
    add('jouer', document.getElementById('btnPlay'));
    // Colonne de l'accueil : sert a caler le squelette statique sur la vraie
    // mise en page (embleme, cartes, pied de page) et a prouver l'absence de
    // saut d'une image a l'autre.
    var m0 = sec ? sec.querySelector('main') : null;
    if (m0) {
      var em = m0.querySelector('svg');
      add('embleme', em);
      var cards = m0.querySelector('div[class*="card"], div > div:nth-of-type(3)');
      add('cartes', cards);
      var ps = m0.querySelectorAll('p');
      add('pied', ps.length ? ps[ps.length - 1] : null);
    }
    add('racine', root);
    var de = document.documentElement;
    var over = [];
    var scope = sec || document.body;
    var all = scope.querySelectorAll('*');
    for (var i = 0; i < all.length && over.length < 6; i++) {
      var el = all[i];
      var ox = getComputedStyle(el).overflowX;
      if (ox !== 'auto' && ox !== 'scroll' && ox !== 'hidden') continue;
      if (el.clientWidth <= 0) continue;
      if (el.scrollWidth - el.clientWidth > 1) {
        over.push({ tag: el.tagName.toLowerCase(), id: el.id || '', sw: el.scrollWidth, cw: el.clientWidth });
      }
    }
    var scrolls = false;
    try {
      var rr = root || document.body;
      scrolls = (de.scrollHeight > de.clientHeight + 1) || (rr.scrollHeight > rr.clientHeight + 1);
    } catch (e) { }
    return {
      ok: true, label: label, page: ACTIVE,
      vw: window.innerWidth, vh: window.innerHeight,
      docSW: de.scrollWidth, docCW: de.clientWidth,
      docSH: de.scrollHeight, docCH: de.clientHeight,
      scrolls: scrolls,
      scrollbars: (de.scrollWidth > de.clientWidth + 1),
      els: els, overflow: over,
      fonts: (document.fonts && document.fonts.status) ? document.fonts.status : 'n/a'
    };
  }
  window.__archRect = rects;

  /* ----------------------------------------------------- banc de mesure */

  function bench(count) {
    count = Math.max(4, Math.min(200, Number(count) || 28));
    var seq = [], prev = ACTIVE, i;
    for (i = 0; i < count; i++) {
      var cand = PAGES[i % PAGES.length];
      if (cand === prev) cand = PAGES[(i + 1) % PAGES.length];
      seq.push(cand); prev = cand;
    }
    var samples = [];
    for (i = 0; i < count; i++) {
      var t = now();
      show(seq[i], { silent: true });
      samples.push(ms(now() - t));
    }
    show('Main', { silent: true });
    var sorted = samples.slice().sort(function (a, b) { return a - b; });
    function pct(p) { return sorted[Math.min(sorted.length - 1, Math.max(0, Math.round(p * (sorted.length - 1))))]; }
    var sum = 0;
    for (i = 0; i < samples.length; i++) sum += samples[i];
    return {
      ok: true, n: count, min: sorted[0], p50: pct(0.5), p95: pct(0.95),
      max: sorted[sorted.length - 1], mean: ms(sum / count), samples: samples
    };
  }

  function report() {
    var mountedList = [];
    for (var p in VIEW) if (has(VIEW, p)) mountedList.push(p);
    return {
      ok: true, ready: READY, mounted: MOUNTED, active: ACTIVE,
      bootMs: ms(BOOT_MS), bootFromNavMs: ms(BOOT_NAV_MS), switches: SWITCHES,
      fonts: (document.fonts && document.fonts.status) ? document.fonts.status : 'n/a',
      url: location.pathname + location.search,
      screens: mountedList, pages: PAGES.slice(),
      sizes: (function () { var o = {}; for (var k in ROOT) if (has(ROOT, k)) o[k] = ROOT[k].querySelectorAll('*').length; return o; })(),
      last: (LOG.length && LOG[LOG.length - 1].screen === ACTIVE) ? LOG[LOG.length - 1] : null,
      errs: ERRS.slice(0, 10)
    };
  }

  /* ------------------------------------------------------------ auto-test */

  /* Etat complet de l'ecran affiche : c'est ce que lit l'auto-test de
     archstone.ps1 (-UiSelfTest) pour decider si l'ecran est vraiment affiche. */
  function probe() {
    var sec = ACTIVE ? SECT[ACTIVE] : null;
    var root = ACTIVE ? ROOT[ACTIVE] : null;
    var cs = sec ? getComputedStyle(sec) : null;
    var txt = root ? (root.innerText || '') : '';
    var toks = txt.match(/\[(?:VERSION|SHA|TAILLE|DATE|FPS|DOSSIER DU DUMP|AUTRE VERSION|AUTRE DOSSIER)\]/g) || [];

    /* Mise en page : tout depassement horizontal est mesure ici, pas a l'oeil.
       On controle documentElement ET chaque conteneur qui defile (tableau,
       journal, panneaux) : scrollWidth doit rester dans clientWidth + 1 px. */
    var de = document.documentElement;
    var bad = [];
    var scope = root || document.body;
    var all = scope.querySelectorAll('*');
    for (var i = 0; i < all.length; i++) {
      var el = all[i];
      var ox = getComputedStyle(el).overflowX;
      if (ox !== 'auto' && ox !== 'scroll' && ox !== 'hidden') continue;
      if (el.clientWidth <= 0) continue;
      var over = el.scrollWidth - el.clientWidth;
      if (over > 1) {
        bad.push({
          tag: el.tagName.toLowerCase(),
          id: el.id || '',
          cls: (el.className && String(el.className).slice(0, 40)) || '',
          sw: el.scrollWidth, cw: el.clientWidth, over: over,
          /* Debut du balisage : sans lui, un <div> anonyme oblige a deviner
             lequel deborde. Tronque pour ne pas noyer le journal. */
          head: String(el.outerHTML || '').slice(0, 150).replace(/\s+/g, ' ')
        });
      }
      if (bad.length >= 8) break;
    }
    var layout = {
      vw: window.innerWidth, vh: window.innerHeight,
      docSW: de.scrollWidth, docCW: de.clientWidth,
      docSH: de.scrollHeight, docCH: de.clientHeight,
      rootSW: root ? root.scrollWidth : 0, rootCW: root ? root.clientWidth : 0,
      bad: bad, ok: (de.scrollWidth <= de.clientWidth + 1) && bad.length === 0
    };

    return {
      page: ACTIVE,
      ready: document.readyState,
      fonts: (document.fonts && document.fonts.status) ? document.fonts.status : 'n/a',
      hasRoot: !!root,
      w: root ? root.scrollWidth : 0,
      h: root ? root.scrollHeight : 0,
      layout: layout,
      nodes: root ? root.querySelectorAll('*').length : 0,
      moustache: (txt.match(/\{\{/g) || []).length,
      tokens: toks,
      bridge: !!window.ArchstoneBridge,
      switches: root ? root.querySelectorAll('[role=switch]').length : 0,
      tabs: root ? root.querySelectorAll('[role=tab]').length : 0,
      radios: root ? root.querySelectorAll('[role=radio]').length : 0,
      screens: MOUNTED,
      activeScreens: host ? host.querySelectorAll('.arch-screen.is-active').length : 0,
      opacity: cs ? cs.opacity : '-',
      visibility: cs ? cs.visibility : '-',
      last: LOG.length ? LOG[LOG.length - 1] : null,
      errs: ERRS.slice(0, 6),
      url: location.pathname,
      text: txt.replace(/\s+/g, ' ').slice(0, 200)
    };
  }

  /* Utilise par l'auto-test : clique le lien de navigation qui mene a 'page'
     depuis l'ecran courant (vrai MouseEvent, donc vrai chemin de code), sinon
     appelle show(). Le lien du bouton JOUER est exclu : un test ne lance jamais
     le jeu. */
  function testSwitch(page) {
    if (PAGES.indexOf(page) < 0) return { ok: false, error: 'ecran inconnu: ' + page };
    if (ACTIVE === page) return { ok: true, screen: page, prev: page, same: true, sync: 0, via: 'deja-affiche' };
    var sec = SECT[ACTIVE];
    var link = null;
    if (sec) {
      var links = sec.querySelectorAll('a[href]');
      for (var i = 0; i < links.length; i++) {
        var h = links[i].getAttribute('href') || '';
        var m = /^([A-Za-z][\w:.-]*?)(?:\.dc)?\.html?(?:[?#].*)?$/.exec(h);
        if (!m || m[1] !== page) continue;
        if (links[i].__ab && links[i].__ab.click) continue;   /* gere par le pont (JOUER) */
        link = links[i];
        break;
      }
    }
    if (link) {
      link.dispatchEvent(new MouseEvent('click', { bubbles: true, cancelable: true, view: window }));
    } else {
      show(page);
    }
    var rec = LOG.length ? LOG[LOG.length - 1] : null;
    return {
      ok: !!(rec && rec.screen === page), screen: rec ? rec.screen : null,
      prev: rec ? rec.prev : null, sync: rec ? rec.sync : null, via: rec ? rec.via : null
    };
  }

  /* ------------------------------------------------------ clics et liens */

  document.addEventListener('click', function (e) {
    CLICK_T0 = null;
    var a = (e.target && e.target.closest) ? e.target.closest('a[href]') : null;
    if (!a) return;
    if (a.__ab && a.__ab.click) return;          /* le pont a son propre gestionnaire */
    var href = a.getAttribute('href') || '';
    var m = /^([A-Za-z][\w:.-]*?)(?:\.dc)?\.html?(?:[?#].*)?$/.exec(href);
    if (!m || PAGES.indexOf(m[1]) < 0) return;   /* lien externe : on ne touche a rien */
    e.preventDefault();
    e.stopPropagation();
    CLICK_T0 = now();
    CLICKED = true;
    show(m[1]);
  }, true);

  /* ---------------------------------------------------------------- boot */

  function fetchText(page) {
    return fetch(page + '.html', { cache: 'no-cache' }).then(function (r) {
      if (!r.ok) throw new Error(page + '.html : HTTP ' + r.status);
      return r.text();
    });
  }

  function nextFrame() {
    return new Promise(function (resolve) {
      if (window.requestAnimationFrame) window.requestAnimationFrame(function () { resolve(); });
      else setTimeout(resolve, 16);
    });
  }

  function boot() {
    if (window.__archPerf) window.__archPerf.mark('boot-script');
    stage = document.getElementById('archstone-stage');
    host = document.getElementById('archstone-screens');
    bootEl = document.getElementById('archstone-boot');

    var t0 = now();
    Promise.all(PAGES.map(fetchText)).then(function (texts) {
      var i;
      if (window.__archPerf) window.__archPerf.mark('ecrans-lus', { ms: Math.round(now() - t0) });
      for (i = 0; i < PAGES.length; i++) TEXTS[PAGES[i]] = texts[i];

      /* Le premier ecran d'abord : la fenetre montre quelque chose tout de
         suite, les six autres se montent derriere. */
      mount('Main');
      show('Main', { silent: true, noLog: true });
      if (window.__archPerf) window.__archPerf.mark('main-monte', { ms: Math.round(now() - t0) });
      stage.classList.remove('is-booting');
      stage.classList.add('is-ready');
      if (bootEl && bootEl.parentNode) bootEl.style.pointerEvents = 'none';

      /* Passation : le squelette statique s'efface en 170 ms, le vrai accueil
         se pose en 160 ms sur la meme geometrie, puis le squelette quitte le
         DOM (sinon il garderait une couche a composer a chaque image). */
      var skel = document.getElementById('archstone-skel');
      if (skel) {
        if (window.ArchstoneI18n) { try { window.ArchstoneI18n.apply(); } catch (e) { } }
        stage.classList.add('is-reveal');
        skel.classList.add('abk-off');
        setTimeout(function () {
          if (skel.parentNode) skel.parentNode.removeChild(skel);
          stage.classList.remove('is-reveal');
        }, 190);
      }

      var rest = PAGES.slice(1);
      (function step(k) {
        if (k >= rest.length) {
          if (window.__archPerf) window.__archPerf.mark('tout-monte');
          BOOT_MS = now() - t0;
          /* Depuis le debut de la navigation (origine de performance), pas
             depuis l'evaluation du script : c'est ce chiffre-la qui compte
             pour "la fenetre s'ouvre en moins de 2 s". */
          BOOT_NAV_MS = Math.round(now());
          READY = true; kick(); return;
        }
        mount(rest[k]);
        nextFrame().then(function () {
          if (k === 0 && window.__archPerf) window.__archPerf.mark('main-peint');
          step(k + 1);
        });
      })(0);
    }).catch(function (e) {
      recordErr(e);
      if (bootEl) {
        bootEl.textContent = 'Archstone : ' + (e && e.message ? e.message : e);
        bootEl.style.color = '#d06a5c';
        bootEl.style.letterSpacing = '0';
        bootEl.style.textTransform = 'none';
        bootEl.style.fontFamily = 'Inter, sans-serif';
        bootEl.style.fontSize = '14px';
      }
    });
  }

  function start() {
    /* [cadre-21-9] La maquette est dessinee en 1280x800. L'ecran entier est mis a
     l'echelle d'un seul bloc (jamais etire) : sur un ecran 21:9 le cadre garde
     son format et des bandes noires comblent les cotes (pillarbox), sur un
     ecran plus haut des bandes apparaissent en haut et en bas (letterbox).
     La valeur est le minimum des deux rapports : le cadre ne deborde jamais. */
  function fitFrame() {
    var box = document.getElementById('archstone-screens');
    var w = 0, h = 0;
    if (box && box.getBoundingClientRect) { var r = box.getBoundingClientRect(); w = r.width; h = r.height; }
    if (!w || !h) { w = window.innerWidth; h = Math.max(0, window.innerHeight - 36); }
    // [zoom 15/12] jamais agrandi : une grande fenetre donne plus de place, pas de plus gros textes (Fate)
    var k = Math.min(1, w / 1280, h / 800);
    if (!(k > 0)) k = 1;
    if (k > 0.999 && k < 1.001) k = 1;
    document.documentElement.style.setProperty('--archstone-fit', String(k));
    // [sans-bandes] le cadre remplit la zone : taille non mise a l'echelle = zone / k (min 1280x800)
    document.documentElement.style.setProperty('--archstone-w', Math.max(1280, Math.floor(w / k)) + 'px');
    document.documentElement.style.setProperty('--archstone-h', Math.max(800, Math.floor(h / k)) + 'px');
  }
  fitFrame();
  window.addEventListener('resize', fitFrame);
  window.Archstone.fit = fitFrame;
  window.Archstone.show = show;
    window.Archstone.shell = {
      show: show, bench: bench, report: report, probe: probe, rects: rects, testSwitch: testSwitch,
      log: LOG, errors: ERRS,
      pages: PAGES,
      get active() { return ACTIVE; },
      get mounted() { return MOUNTED; },
      get ready() { return READY; },
      get bootMs() { return BOOT_MS; },
      get switches() { return SWITCHES; },
      remount: function () { VIEW = {}; SECT = {}; ROOT = {}; MOUNTED = 0; ACTIVE = null; host.innerHTML = ''; for (var i = 0; i < PAGES.length; i++) mount(PAGES[i]); show('Main', { silent: true }); }
    };
    if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', boot);
    else boot();
  }

  if (window.Archstone) start();
  else {
    /* support.js absent : rien a faire, app.html affichera son voile. */
    if (window.console) console.error('[archstone] support.js n\'a pas charge');
  }
})();
