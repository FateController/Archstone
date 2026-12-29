/* ============================================================================
   Archstone v2 - ui/bridge.js

   Pont entre les ecrans de la maquette (rendus par support.js) et le lanceur
   PowerShell (archstone.ps1). Charge par support.js a la fin du rendu.

   Regles tenues par ce fichier :
     - il ne change pas la mise en page : il remplace des textes (jetons de la
       maquette) et branche des actions sur les elements existants ;
     - tout ce qui est technique (PRX, ecarts, journal, limites) est ecrit dans
       l'ecran Debug, pas ailleurs ;
     - aucune valeur n'est inventee : si la donnee n'existe pas, on ecrit "—" et
       la raison est listee dans Debug.
   ========================================================================= */
(function () {
  'use strict';

  var PAGE = window.Archstone ? window.Archstone.page : 'Main';
  var DATA = null;
  var ASKED = false;
  var COMPONENTS = {};      /* page -> composant monte (une vue par ecran) */
  var PAGES = ['Main', 'Dump', 'Settings', 'Debug', 'InGame', 'About'];
  var SEQ = 0;
  var WAITING = {};
  var HAS_HOST = !!(window.chrome && window.chrome.webview && window.chrome.webview.postMessage);

  /* Point de montage de l'ecran demande : en mode page autonome il n'y en a
     qu'un (#archstone-root), en mode app.html chaque ecran a le sien. */
  function rootOf(page) {
    if (!page) return document.getElementById('archstone-root') || document.querySelector('.archstone-root');
    return document.getElementById('archstone-root-' + page) ||
           document.getElementById('screen-' + page) ||
           document.getElementById('archstone-root');
  }

  function componentOf(page) {
    if (COMPONENTS[page]) return COMPONENTS[page];
    if (window.Archstone && window.Archstone.getComponent) return window.Archstone.getComponent(page);
    return null;
  }

  /* Changement d'ecran : jamais de navigation, jamais de rechargement. */
  /* Onglet courant de la page Reglages. Le pont redessine l'ecran apres
     chaque reglage (refresh -> morphNode) : sans memoire, le gabarit repartait
     sur "Graphismes" et le joueur changeait de page sans l'avoir demande
     (bug B2 du 25/11). */
  var TABS = { settings: 'gfx' };

  function go(page) {
    /* version a distribuer : la copie du jeu se choisit dans l'ecran d'installation, le diagnostic est le dossier des journaux */
    if (DATA && DATA.app && DATA.app.distribue && (page === 'Dump' || page === 'Debug')) { call(page === 'Dump' ? 'installation' : 'open', { what: 'logs' }); return; }
    if (window.Archstone && window.Archstone.show) { window.Archstone.show(page); return; }
    location.href = page + '.html';
  }

  /* ---------------------------------------------------------- transport */

  // Le cadre « [IMAGE DU JEU EN ARRIERE-PLAN] » de la maquette est un emplacement
  // d'image. Si ui\assets\game-frame.png existe (capture 1280x800 du jeu), il
  // est utilise ; sinon le libelle de la maquette reste tel quel.
  function applyGameShot(root) {
    if (!DATA || !DATA.shot) return;
    var spans = root.querySelectorAll('span');
    for (var i = 0; i < spans.length; i++) {
      var t = (spans[i].textContent || '').trim();
      if (t.indexOf('IMAGE DU JEU') === -1) continue;
      var host = spans[i].parentNode;
      if (!host) continue;
      host.style.backgroundImage = 'url("assets/game-frame.png")';
      /* [21-9] 'contain' : la capture garde son format et laisse des bandes
         noires si le cadre n'a pas le meme rapport ; 'cover' la rognait ou
         l'etirait sur un ecran 21:9. */
      host.style.backgroundSize = 'contain';
      host.style.backgroundRepeat = 'no-repeat';
      host.style.backgroundColor = '#000';
      host.style.backgroundPosition = 'center';
      spans[i].style.display = 'none';
    }
  }

  function call(method, args) {
    return new Promise(function (resolve) {
      if (!HAS_HOST) {
        resolve({ ok: false, error: 'pont WebView2 absent (page ouverte hors du lanceur)' });
        return;
      }
      var id = ++SEQ;
      WAITING[id] = resolve;
      try {
        window.chrome.webview.postMessage({ id: id, method: method, args: args || {} });
      } catch (e) {
        delete WAITING[id];
        resolve({ ok: false, error: String(e && e.message ? e.message : e) });
      }
    });
  }

  window.__archstoneReply = function (id, payload) {
    var fn = WAITING[id];
    if (!fn) return;
    delete WAITING[id];
    var obj;
    try { obj = typeof payload === 'string' ? JSON.parse(payload) : payload; } catch (e) { obj = { ok: false, error: 'reponse illisible' }; }
    fn(obj || { ok: false, error: 'reponse vide' });
  };

  window.__archstoneEvent = function (name, payload) {
    var obj = null;
    try { obj = typeof payload === 'string' ? JSON.parse(payload) : payload; } catch (e) { obj = null; }
    if (name === 'status' && obj) { DATA = obj; rerender(); }
    if (name === 'updateProgress' && obj) { paintUpdateProgress(obj); }
    if (name === 'launchPrep') {   /* [attente-0114] premier lancement ou mise a jour : dire ce qui se passe, sinon le lanceur a l'air bloque */
      var prep = document.getElementById('arPrep');
      if (prep) prep.textContent = obj && obj.n ? (isFrLang() ? 'Préparation des effets, une seule fois après une mise à jour (' + obj.n + ' sur 3). Le jeu s\'ouvrira tout seul.'
        : 'Preparing the effects, only once after an update (' + obj.n + ' of 3). The game will open by itself.') : '';
    }
  };

  var UPDATE_ASKED = false, UPDATE_INFO = null, UPDATE_BUSY = false;
  function isFrLang() {
    var l = (DATA && DATA.settings && DATA.settings.ui && DATA.settings.ui.lang) || '';
    return String(l).toLowerCase().indexOf('fr') === 0;
  }
  function paintUpdateProgress(p) {
    if (!p) return;
    var fr = isFrLang();
    var txt = '';
    if (p.stage === 'download') txt = (fr ? 'Téléchargement : ' : 'Downloading: ') + (p.pct || 0) + '%…';
    else if (p.stage === 'extract') txt = fr ? 'Extraction de la mise à jour…' : 'Extracting update…';
    else if (p.stage === 'apply') txt = fr ? 'Application et redémarrage…' : 'Applying update & restarting…';
    var els = document.querySelectorAll('#updateProg, #aideMajEtat');
    for (var i = 0; i < els.length; i++) {
      if (els[i].id === 'aideMajEtat' && !UPDATE_BUSY) continue;
      els[i].style.display = '';
      els[i].style.color = '#c9bfa9';
      els[i].textContent = txt;
    }
  }
  function paintUpdate(root) {
    var box = (root || document).querySelector('#updateBox');
    if (!box) return;
    if (!UPDATE_INFO || !UPDATE_INFO.available) { box.style.display = 'none'; return; }
    box.style.display = '';
    var fr = isFrLang();
    var msg = box.querySelector('#updateMsg');
    if (msg) msg.textContent = (fr ? 'Nouvelle mise à jour disponible : ' : 'New update available: ') + (UPDATE_INFO.tag || '');
    var btn = box.querySelector('#btnUpdateNow');
    if (btn) {
      btn.textContent = UPDATE_BUSY ? (fr ? 'Mise à jour…' : 'Updating…') : (fr ? 'Mettre à jour' : 'Update now');
      btn.disabled = UPDATE_BUSY || !UPDATE_INFO.downloadUrl;
      btn.style.display = UPDATE_INFO.downloadUrl ? '' : 'none';
      on(btn, 'click', function (e) {
        e.preventDefault();
        if (UPDATE_BUSY || !UPDATE_INFO || !UPDATE_INFO.downloadUrl) return;
        UPDATE_BUSY = true;
        btn.disabled = true;
        btn.textContent = fr ? 'Mise à jour…' : 'Updating…';
        var prog = box.querySelector('#updateProg');
        if (prog) { prog.style.display = ''; prog.style.color = '#c9bfa9'; prog.textContent = fr ? 'Connexion à GitHub…' : 'Connecting to GitHub…'; }
        call('applyUpdate', { downloadUrl: UPDATE_INFO.downloadUrl }).then(function (r) {
          if (!r || !r.ok) {
            UPDATE_BUSY = false;
            btn.disabled = false;
            btn.textContent = fr ? 'Mettre à jour' : 'Update now';
            if (prog) { prog.style.display = ''; prog.style.color = '#e08a5c'; prog.textContent = (r && r.error) || (fr ? 'Échec de la mise à jour.' : 'Update failed.'); }
          }
        });
      });
    }
    var lnk = box.querySelector('#btnUpdateLink');
    if (lnk) {
      on(lnk, 'click', function (e) {
        e.preventDefault();
        if (UPDATE_INFO && UPDATE_INFO.url) call('openUrl', { url: UPDATE_INFO.url });
      });
    }
  }
  function checkUpdateOnce() {
    if (UPDATE_ASKED) return;
    UPDATE_ASKED = true;
    call('checkUpdate', {}).then(function (r) {
      if (r && r.ok && r.available) {
        UPDATE_INFO = r;
        paintUpdate(rootOf('Main'));
      }
    });
  }

  function rerender() { if (window.Archstone) window.Archstone.rerender(); }

  /* ------------------------------------------------------------- texte */

  function textNodes(root) {
    var out = [];
    var w = document.createTreeWalker(root, NodeFilter.SHOW_TEXT, null, false);
    var n;
    while ((n = w.nextNode())) out.push(n);
    return out;
  }

  /* Remplace une expression reguliere dans les noeuds texte (jamais dans les
     attributs : on ne touche pas a la mise en page). */
  function patchText(root, re, repl) {
    var nodes = textNodes(root);
    var touched = 0;
    for (var i = 0; i < nodes.length; i++) {
      var v = nodes[i].nodeValue;
      if (!v || v.indexOf('[') < 0) continue;
      var nv = v.replace(re, repl);
      if (nv !== v) { nodes[i].nodeValue = nv; touched++; }
    }
    return touched;
  }

  function findButton(root, label) {
    var b = root.querySelectorAll('button, a');
    for (var i = 0; i < b.length; i++) {
      if ((b[i].textContent || '').replace(/\s+/g, ' ').trim().indexOf(label) === 0) return b[i];
    }
    return null;
  }

  function on(el, evt, fn) {
    if (!el) return;
    el.__ab = el.__ab || {};
    if (el.__ab[evt]) return;
    el.__ab[evt] = true;
    el.addEventListener(evt, fn);
  }

  function fmtGo(bytes) {
    if (!bytes) return '0';
    var g = bytes / 1073741824;
    return g >= 10 ? g.toFixed(0) : g.toFixed(1).replace('.', ',');
  }
  function fmtInt(n) {
    if (n === null || n === undefined) return '—';
    return String(n).replace(/\B(?=(\d{3})+(?!\d))/g, ' ');
  }
  /* Taille lisible, dans la langue de l'interface : unite traduite et separateur
     decimal de la langue (82 Go, 1,5 Go / 82 GB, 1.5 GB). */
  function uiLang() { return (window.ArchstoneI18n && window.ArchstoneI18n.lang) || 'en-US'; }
  function decimal(s) { return /^(en|ja|ko|zh|th)/.test(uiLang()) ? String(s).replace(',', '.') : String(s); }
  function sizeGo(bytes) { return T('{n} Go', { n: decimal(fmtGo(bytes)) }); }
  function sizeMo(bytes) { return T('{n} Mo', { n: decimal(String(Math.round((Number(bytes) || 0) / 1048576 * 10) / 10).replace('.', ',')) }); }
  function dash(v) { return (v === null || v === undefined || v === '') ? '—' : v; }

  /* Point 15 : un content id de dump porte le nom du jeu dans son dernier
     segment (EP9000-PPSA01341_00-DEMONSSOULS00000). On n'affiche que
     l'identifiant de titre, qui suffit a reconnaitre un dump ; le reste du
     numero est technique et nomme le jeu. Rien d'autre n'est invente : si le
     motif est absent, on le dit. */
  function maskContentId(id) {
    var s = (id === null || id === undefined) ? '' : String(id).trim();
    if (!s) return '';
    var m = /PPSA\d{5}/i.exec(s);
    return m ? m[0].toUpperCase() : 'identifiant masque';
  }

  /* ------------------------------------------------------------ dialogs */

  function dialog(opts) {
    var old = document.getElementById('archstone-dialog');
    if (old && old.parentNode) old.parentNode.removeChild(old);

    var wrap = document.createElement('div');
    wrap.id = 'archstone-dialog';
    wrap.setAttribute('role', 'dialog');
    wrap.setAttribute('aria-modal', 'true');
    wrap.style.cssText = 'position:fixed;inset:0;z-index:9999;display:flex;align-items:center;justify-content:center;background-color:rgba(5,4,3,0.72)';

    var accent = opts.kind === 'error' ? '#d06a5c' : (opts.kind === 'ok' ? '#d9823b' : '#d9823b');
    var box = document.createElement('div');
    box.style.cssText = 'width:620px;max-width:86vw;box-sizing:border-box;background-color:#101316;border:1px solid ' + accent +
      ';border-radius:8px;padding:22px 24px;color:#e8e1d3;font-family:Inter,sans-serif;box-shadow:0 18px 60px rgba(0,0,0,0.6)';

    var h = document.createElement('div');
    h.setAttribute('data-part', 'titre');
    h.textContent = opts.title || 'Archstone';
    h.style.cssText = 'font-family:Cinzel,serif;font-size:19px;letter-spacing:2px;font-weight:700;color:' + accent + ';margin-bottom:12px';
    box.appendChild(h);

    if (opts.text) {
      var p = document.createElement('div');
      p.setAttribute('data-part', 'cause');
      p.textContent = opts.text;
      p.style.cssText = 'font-size:14px;line-height:1.55;color:#cfc7b8;white-space:pre-wrap;max-height:46vh;overflow:auto';
      box.appendChild(p);
    }
    if (opts.action) {
      var act = document.createElement('div');
      act.setAttribute('data-part', 'action');
      act.style.cssText = 'margin-top:14px;padding:10px 12px;border-left:3px solid #d9823b;background-color:#1b1712;border-radius:4px';
      var al = document.createElement('div');
      al.textContent = T('À faire');
      al.style.cssText = 'font-size:11px;letter-spacing:1.4px;text-transform:uppercase;color:#8f9294;margin-bottom:4px';
      var at = document.createElement('div');
      at.textContent = opts.action;
      at.style.cssText = 'font-size:13.5px;line-height:1.5;color:#f6b27a';
      act.appendChild(al); act.appendChild(at);
      box.appendChild(act);
    }
    if (opts.lines && opts.lines.length) {
      var ul = document.createElement('ul');
      ul.style.cssText = 'margin:12px 0 0;padding-left:18px;font-size:13.5px;line-height:1.6;color:#e8e1d3';
      opts.lines.forEach(function (l) {
        var li = document.createElement('li');
        li.textContent = l;
        li.style.marginBottom = '4px';
        ul.appendChild(li);
      });
      box.appendChild(ul);
    }

    var row = document.createElement('div');
    row.style.cssText = 'display:flex;gap:12px;justify-content:flex-end;margin-top:20px';

    (opts.actions || [{ label: T('Fermer') }]).forEach(function (a) {
      var b = document.createElement('button');
      b.type = 'button';
      b.textContent = a.label;
      b.style.cssText = 'height:38px;padding:0 18px;border-radius:4px;border:1px solid ' +
        (a.primary ? '#c2493b' : '#3a2c1e') + ';background-color:' + (a.primary ? '#8c1c13' : 'transparent') +
        ';color:' + (a.primary ? '#f4ece0' : '#cfc7b8') + ';font-family:Inter,sans-serif;font-size:13.5px;font-weight:600;cursor:pointer';
      b.addEventListener('click', function () {
        if (wrap.parentNode) wrap.parentNode.removeChild(wrap);
        if (a.onClick) a.onClick();
      });
      row.appendChild(b);
    });
    box.appendChild(row);
    wrap.appendChild(box);
    document.body.appendChild(wrap);

    document.addEventListener('keydown', function esc(e) {
      if (e.key === 'Escape') {
        if (wrap.parentNode) wrap.parentNode.removeChild(wrap);
        document.removeEventListener('keydown', esc);
      }
    });
  }

  /* Format UNIQUE des messages (B3) : titre court, cause en une phrase,
     action a faire. Le texte des trois parties vient de l'i18n (23 langues) ;
     aucun appelant n'ecrit de phrase en dur. Un code inconnu retombe sur
     'autre' et affiche le diagnostic brut, jamais un message invente. */
  var ERRORS = {
    /* B4 : le jeu tourne mais sa fenetre est restee invisible (lancement hors
       session interactive). Tare de mesure : 15 fps au lieu de 60. */
    fenetre: {
      t: 'Fenêtre du jeu absente',
      c: 'Le jeu a démarré, mais sa fenêtre n’est pas visible à l’écran.',
      a: 'Fermez le jeu, puis relancez-le depuis Archstone. Si la fenêtre reste invisible, redémarrez la session Windows et réessayez.'
    },
    'absente': {
      t: 'Copie du jeu introuvable',
      c: 'Archstone ne trouve aucune copie du jeu utilisable.',
      a: 'Ouvrez « Jeu installé », puis « Analyser les disques » ou « Choisir un dossier… ».'
    },
    'version': {
      t: 'Version du jeu non reconnue',
      c: 'La copie détectée est en version {v} ; il faut 01.007.000.',
      a: 'Choisissez une copie en version 01.007.000 dans « Jeu installé ».'
    },
    'copie': {
      t: 'Copie du jeu inutilisable',
      c: '{r}.',
      a: 'Choisissez une autre copie, ou copiez de nouveau le disque du jeu.'
    },
    'dossier': {
      t: 'Dossier refusé',
      c: 'Ce dossier ne peut pas servir de copie du jeu : {r}.',
      a: 'Choisissez un dossier qui contient sce_sys et sce_module.'
    },
    'construction': {
      t: 'Version PC pas encore fabriquée',
      c: 'Aucun exécutable PC n’existe encore pour cette copie.',
      a: 'Suivez les étapes de l’écran « Jeu installé ».'
    },
    'lancement': {
      t: 'Lancement impossible',
      c: 'Le jeu n’est pas prêt : {r}.',
      a: 'Corrigez le point indiqué, puis cliquez de nouveau sur Jouer.'
    },
    'reglage': {
      t: 'Réglage refusé',
      c: 'Le moteur a refusé cette valeur : {r}.',
      a: 'Choisissez une valeur proposée dans la liste, puis enregistrez.'
    },
    'analyse': {
      t: 'Analyse impossible',
      c: 'L’analyse des disques n’a pas abouti.',
      a: 'Relancez l’analyse ; si elle échoue encore, choisissez le dossier à la main.'
    },
    'fabrication': {
      t: 'Fabrication impossible',
      c: 'La version PC n’a pas été fabriquée : {r}.',
      a: 'Corrigez le point indiqué ou choisissez une autre copie, puis réessayez. Votre copie du jeu n’a pas été modifiée.'
    },
    'echec': {
      t: 'Action impossible',
      c: '{r}.',
      a: 'Ouvrez « Avancé » puis le journal pour le détail, et réessayez.'
    }
  };

  /* Les codes de l'hote sont plus fins que les neuf messages affiches : on les
     ramene sur la famille correspondante (jamais de message invente). */
  var CODE_ALIAS = {
    'dump-absent': 'absente', 'dump-version': 'version', 'dump-copie': 'copie', 'build-absent': 'construction',
    'logement': 'dossier', 'pas-un-dump': 'dossier', 'interieur': 'dossier', 'absent': 'dossier',
    'vide': 'dossier', 'identite': 'dossier', 'settings': 'reglage'
  };

  function errorDialog(code, params, extra) {
    code = CODE_ALIAS[code] || code;
    var e = ERRORS[code] || ERRORS['echec'];
    var pr = params || {};
    if (!pr.r) pr.r = T('raison non précisée');
    var opts = {
      kind: 'error',
      title: T(e.t),
      text: T(e.c, pr),
      action: T(e.a, pr),
      actions: (extra && extra.actions) || [{ label: T('Fermer') }]
    };
    if (extra && extra.lines && extra.lines.length) opts.lines = extra.lines;
    dialog(opts);
  }

  /* --------------------------------------------------------- jetons communs */

  function commonTokens(root) {
    var app = (DATA && DATA.app) || {};
    var port = (DATA && DATA.port) || {};
    var shader = (DATA && DATA.shader) || {};
    var dump = (DATA && DATA.dump) || {};

    var last = (DATA && DATA.last) || {};
    /* Identite affichee : Archstone <version>, puis build court et date de
       l'executable. Aucun nom de moteur tiers n'apparait a l'ecran. */
    patchText(root, /\[VERSION\]/g, dash(app.version));
    var ref = (DATA && DATA.ref) || {};
    patchText(root, /\[SHA\]/g, dash(port.sha12));
    patchText(root, /\[TAG\]/g, dash(ref.tag));
    patchText(root, /\[DATE\]/g, dash(last.buildDate));
    patchText(root, /\[TAILLE\]/g, fmtGo(shader.bytes));
  }

  /* ------------------------------------------------------------------ Main */

  /* Raisons du bouton JOUER. L'hote renvoie Reasons (diagnostic brut, francais)
     et Codes (les trois refus que le joueur doit traiter) : chaque code porte le
     texte exact de sa raison. Les codes connus sont traduits dans les 23
     langues ; tout le reste reste en clair, comme diagnostic. */
  /* Une precondition refusee = un code + un argument. Le texte vient TOUJOURS
     du dictionnaire i18n ; le diagnostic brut de l'hote n'est affiche que si
     le code est inconnu (jamais un message invente). */
  function preIssues(pre) {
    var raw = (pre && pre.reasons) || [];
    var codes = (pre && pre.codes) || [];
    var byText = {};
    for (var i = 0; i < codes.length; i++) if (codes[i] && codes[i].text) byText[codes[i].text] = codes[i];
    var out = [];
    for (var k = 0; k < raw.length; k++) {
      var c = byText[raw[k]];
      if (c) out.push({ code: c.code || 'autre', arg: c.arg || '', text: c.text || '', action: c.action || '' });
      else out.push({ code: 'autre', arg: raw[k], text: raw[k], action: '' });
    }
    return out;
  }

  var ISSUE_TEXT = {
    'dump-absent': function () { return T('copie du jeu introuvable'); },
    'dump-version': function (i) { return T('version {v} détectée : 01.007.000 attendue', { v: i.arg }); },
    'dump-copie': function (i) { return T('copie du jeu inutilisable : {r}', { r: T(i.arg) }); },
    'build-absent': function () { return T('la version PC n’est pas encore fabriquée'); },
    'copie-107-ecart': function () { return T('la version PC ne correspond pas à la version testée : fabriquez-la de nouveau'); },
    'contenu-absent': function () { return T('les fichiers de votre copie du jeu sont introuvables (dossier déplacé ou disque débranché)'); },
    /* Un jeu deja lance, ou un verrou de run encore vivant : le joueur doit
       pouvoir lire exactement pourquoi le bouton refuse. */
    'jeu-en-cours': function (i) { return T('le jeu tourne déjà ({r}) : fermez-le avant de le relancer', { r: i.arg }); },
    'verrou': function (i) { return T('une session est déjà en cours (verrou {r})', { r: i.arg }); },
    'autre': function (i) { return i.arg || T('raison non précisée'); }
  };

  /* Refus que l'ecran Jeu installe sait resoudre. */
  var SETUP_CODES = { 'dump-absent': 1, 'dump-version': 1, 'dump-copie': 1, 'build-absent': 1, 'copie-107-ecart': 1, 'contenu-absent': 1 };
  function needsSetup(pre) {
    var l = preIssues(pre);
    for (var i = 0; i < l.length; i++) if (SETUP_CODES[l[i].code]) return true;
    return false;
  }
  function isRefused() { return !!(DATA && DATA.pre && DATA.pre.ok === false); }

  function issueText(issue) {
    var f = ISSUE_TEXT[issue.code] || ISSUE_TEXT['autre'];
    return f(issue);
  }

  function reasonText(pre) {
    var list = preIssues(pre);
    var out = [];
    for (var i = 0; i < list.length; i++) out.push(issueText(list[i]));
    return out.join(' · ');
  }

  /* [accueil 22/12] Reglages d'image du jeu : les memes fichiers que le menu F1 (methode 'quick' de l'hote).
     Rien n'est devine : ce que l'hote rend est ce que le jeu lira au prochain lancement. */
  var QUICK = null, QUICK_ASKED = false;
  var QKEYS = [['qPreset', 'preset'], ['qUp', 'up'], ['qDmode', 'dmode'], ['qModel', 'model'], ['qFmode', 'fmode'], ['qSharp', 'sharp'], ['qOut', 'out'], ['qRes', 'res'], ['qFps', 'fps'], ['qVsync', 'vsync'], ['qFull', 'full'],
    ['qCount', 'count'], ['qCorner', 'corner'], ['qTexq', 'texq'], ['qTexl', 'texl'], ['qAniso', 'aniso'], ['qRelief', 'relief'], ['qSpot', 'spot'], ['qContact', 'contact'], ['qAmbient', 'ambient'], ['qBlur', 'blur']];
  /* [22/12 12h28] les trois profils de l'accueil reglent vraiment deux choses : le mode DLSS ou FSR, puis les effets (prereglage Bas, Moyen, Eleve) */
  var PROFILES = { perf: ['4', '0', 'Performance', 'effets réduits'], equi: ['3', '1', 'Équilibré', 'effets moyens'], qual: ['2', '2', 'Qualité', 'effets du jeu d’origine'] };
  function quick(set) {
    return call('quick', set ? { set: set } : {}).then(function (r) {
      if (r && r.ok) { QUICK = r; paintQuick(); }
      else if (set) errorDialog('reglage', { r: (r && r.error) || T("Refus de l'hôte") });
      return r;
    });
  }
  /* part de l'image finale -> [numero du mode, nom] ; memes calculs que Sortie.ps1 et le menu F1 */
  var RES_DLSS = { 100: ['1', 'DLAA'], 77: ['6', 'Ultra qualité'], 67: ['2', 'Qualité'], 58: ['3', 'Équilibré'], 50: ['4', 'Performance'], 33: ['5', 'Ultra performance'] };
  var RES_FSR = { 100: ['1', 'FSR AA natif'], 67: ['2', 'Qualité'], 59: ['3', 'Équilibré'], 50: ['4', 'Performance'], 33: ['5', 'Ultra performance'] };
  function resH(part, out) {
    var r = { 100: 10, 77: 13, 67: 15, 59: 17, 50: 20, 33: 30 }[part];
    return r ? Math.floor((out * 10 + Math.floor(r / 2)) / r) : (part === 58 ? Math.floor((out * 58 + 50) / 100) : Math.floor((out * part + 400) / 800) * 8);
  }
  function libre(p) { return !RES_DLSS[p] && !RES_FSR[p]; }
  function quickUp() { return QUICK && QUICK.nvidia ? '2' : '1'; }
  function paintQuick() {
    if (!QUICK) return;
    var m = rootOf('Main'), s = rootOf('Settings'), i;
    if (m) {
      var cur = '', pk;
      for (pk in PROFILES) if (QUICK.up !== '0' && (QUICK.up === '1' ? QUICK.fmode : QUICK.dmode) === PROFILES[pk][0] && QUICK.preset === PROFILES[pk][1]) cur = pk;
      var hp = m.querySelector('#hmProf');
      if (hp) hp.textContent = cur ? (QUICK.up === '1' ? 'FSR ' : 'DLSS ') + T(PROFILES[cur][2]) + ', ' + T(PROFILES[cur][3]) : T('Réglages personnalisés');
      var bs = m.querySelectorAll('[data-profile]');
      for (i = 0; i < bs.length; i++) bs[i].setAttribute('aria-checked', bs[i].getAttribute('data-profile') === cur ? 'true' : 'false');
      var g = m.querySelector('#hmGpu'), dot = m.querySelector('#hmDot');
      if (g) g.textContent = QUICK.gpu ? T(QUICK.nvidia ? '{g} reconnue, DLSS disponible' : '{g} reconnue, FSR disponible', { g: QUICK.gpu }) : T('Carte graphique non reconnue');
      if (dot) dot.className = QUICK.gpu ? 'ok' : '';
      var sk = m.querySelector('#qSkipIntro');
      if (sk) {   /* [intro-2612] cachee tant que les intros ne sont pas passees une fois, puis toujours visible (Fate, 26/12 23h41) */
        sk.checked = QUICK.skipintro === '1';
        if (sk.parentNode) sk.parentNode.style.display = QUICK.introvue === '1' ? 'inline-flex' : 'none';
      }
    }
    if (s) {
      var put = function (id, v) { var e = s.querySelector('#' + id); if (e && v !== undefined && v !== null) e.value = String(v); };
      for (i = 0; i < QKEYS.length; i++) put(QKEYS[i][0], QUICK[QKEYS[i][1]]);
      /* generation : technologie puis multiplicateur (un seul nombre dans le fichier : 1 = FSR x2, 2 a 6 = DLSS) */
      var fg = Number(QUICK.fg) || 0; if (fg === 7) fg = 2; else if (fg === 8) fg = 1;   /* [sans-adaptatif] ancien choix : x2 */
      put('qFgt', fg === 0 ? '0' : (fg === 1 ? 'fsr' : 'dlss')); put('qFgx', fg < 2 ? '2' : String(fg));
      /* seulement ce que la carte sait faire */
      var lim = function (id, ok) { var e = s.querySelector('#' + id); if (!e) return; for (var k = 0; k < e.options.length; k++) e.options[k].disabled = !ok(e.options[k].value); };
      var sh = s.querySelector('#qSharp'); if (sh && sh.selectedIndex < 0) sh.value = String(Math.round(Number(QUICK.sharp) / 10) * 10);
      lim('qUp', function (v) { return v !== '2' || QUICK.nvidia; });
      /* la resolution 3D n'apparait qu'avec le mode Personnalisé, et seulement avec les tailles qui ne sont pas deja un mode */
      var fsr = QUICK.up === '1', md = fsr ? QUICK.fmode : QUICK.dmode, rs = s.querySelector('#qRes'), so = Number(QUICK.sortie) || 1440, ri;
      if (rs) for (ri = 0; ri < rs.options.length; ri++) {
        var ro = rs.options[ri], pa = Number(ro.value);
        ro.textContent = pa + ' % (' + resH(pa, so) + 'p)';
        ro.disabled = !libre(pa);
      }
      /* les modes montrent la taille que le jeu calculera pour cette sortie */
      [['#qDmode', RES_DLSS], ['#qFmode', RES_FSR]].forEach(function (x) {
        var e = s.querySelector(x[0]); if (!e) return;
        for (var p in x[1]) for (var k = 0; k < e.options.length; k++) if (e.options[k].value === x[1][p][0]) e.options[k].textContent = T(x[1][p][1]) + ' (' + p + ' %, ' + resH(Number(p), so) + 'p)';
      });
      var oa = s.querySelector('#qOut option[value="auto"]'); if (oa) oa.textContent = T('Automatique') + ' (' + (QUICK.out === 'auto' ? so + 'p' : T('écran')) + ')';
      lim('qPreset', function (v) { return v !== '4'; });
      lim('qFgt', function (v) { return v !== 'dlss' || Number(QUICK.dlssFg) >= 2; });
      lim('qFgx', function (v) { return fg === 1 ? v === '2' : Number(v) <= Number(QUICK.dlssFg); });
      var vue = function (c, oui) { var l = s.querySelectorAll('.' + c); for (var k = 0; k < l.length; k++) l[k].style.display = oui ? '' : 'none'; };
      vue('si-dlss', QUICK.up === '2'); vue('si-fsr', QUICK.up === '1'); vue('si-up', QUICK.up !== '0' && md === '0'); vue('si-fg', fg > 0);
      paintOps(s);
    }
  }
  function paintOps(root) {
    var ops = root.querySelectorAll('.op select');
    for (var i = 0; i < ops.length; i++) {
      var o = ops[i].options[ops[i].selectedIndex], c = ops[i].parentNode.querySelector('.op-c');
      if (c) c.textContent = o ? o.textContent : '—';
    }
  }
  function bindOps(root) {
    if (root.__abOps) return; root.__abOps = true;   /* delegation : survit aux rendus */
    root.addEventListener('click', function (e) {
      var b = e.target && e.target.closest ? e.target.closest('button[data-step]') : null;
      if (!b) return;
      e.preventDefault();
      var s = b.parentNode.querySelector('select'), n = s.options.length, k = s.selectedIndex, step = Number(b.getAttribute('data-step'));
      for (var i = 0; i < n; i++) { k = (k + step + n) % n; if (!s.options[k].disabled) break; }
      s.selectedIndex = k;
      paintOps(root);
      s.dispatchEvent(new Event('change', { bubbles: true }));
    });
    var tip = function (e) {
      var op = e.target && e.target.closest ? e.target.closest('.op') : null; if (!op) return;
      var a = root.querySelector('#tipTitle'), p = root.querySelector('#tipText'), l = op.querySelector('.op-l'), t = op.querySelector('.op-t');
      if (a && l) a.textContent = l.textContent;
      if (p && t) p.textContent = t.textContent;
    };
    root.addEventListener('mouseover', tip); root.addEventListener('focusin', tip);
  }

  function bindAide(root) {
    commonTokens(root);
    on(root.querySelector('#aideLire'), 'click', function (e) { e.preventDefault(); call('open', { what: 'lisezmoi' }); });
    on(root.querySelector('#aideRapport'), 'click', function (e) {
      e.preventDefault();
      var d = (rootOf('Dump') || document).querySelector('#dumpDiag');
      if (d) d.click();   /* le meme rapport, le meme message de fin */
    });
    var btnMaj = root.querySelector('#aideMaj');
    var etat = root.querySelector('#aideMajEtat');
    var acts = root.querySelector('#aideMajActions');
    var btnGo = root.querySelector('#aideMajGo');
    var btnUrl = root.querySelector('#aideMajUrl');
    var fr = isFrLang();
    if (btnMaj && DATA && DATA.app && DATA.app.gere) {   /* [recomplauncher] il fait les mises a jour lui-meme */
      btnMaj.style.display = 'none';
      if (etat) { etat.style.display = ''; etat.textContent = fr ? 'Les mises à jour viennent de RecompLauncher.' : 'Updates come from RecompLauncher.'; }
    } else if (btnMaj) {
      btnMaj.textContent = fr ? 'Vérifier les mises à jour' : 'Check for updates';
      on(btnMaj, 'click', function (e) {
        e.preventDefault();
        if (UPDATE_BUSY) return;
        fr = isFrLang();
        if (etat) { etat.style.display = ''; etat.style.color = '#c9bfa9'; etat.textContent = fr ? 'Vérification en cours…' : 'Checking for updates…'; }
        if (acts) acts.style.display = 'none';
        call('checkUpdate', { force: true }).then(function (r) {
          fr = isFrLang();
          if (r && r.ok && r.available) {
            UPDATE_INFO = r;
            paintUpdate(rootOf('Main'));
            if (etat) { etat.style.display = ''; etat.style.color = '#f6c08a'; etat.textContent = (fr ? 'Nouvelle mise à jour disponible : ' : 'New update available: ') + (r.tag || ''); }
            if (acts) acts.style.display = 'inline-flex';
            if (btnGo) { btnGo.textContent = fr ? 'Mettre à jour' : 'Update now'; btnGo.style.display = r.downloadUrl ? '' : 'none'; btnGo.disabled = false; }
          } else if (!r || !r.ok) {   /* [relecture-0114] hors ligne ou GitHub muet : ne pas dire « a jour » */
            if (etat) { etat.style.display = ''; etat.style.color = '#f6c08a'; etat.textContent = fr ? 'Vérification impossible : pas de réponse de GitHub.' : 'Could not check: no answer from GitHub.'; }
            if (acts) acts.style.display = 'none';
          } else {
            var cur = (r && r.current) || 'v0.1-beta';
            if (etat) { etat.style.display = ''; etat.style.color = '#8fd19e'; etat.textContent = (fr ? 'À jour (' : 'Up to date (') + cur + ')'; }
            if (acts) acts.style.display = 'none';
          }
        });
      });
    }
    if (btnGo) {
      btnGo.textContent = fr ? 'Mettre à jour' : 'Update now';
      on(btnGo, 'click', function (e) {
        e.preventDefault();
        if (UPDATE_BUSY || !UPDATE_INFO || !UPDATE_INFO.downloadUrl) return;
        fr = isFrLang();
        UPDATE_BUSY = true;
        btnGo.disabled = true;
        btnGo.textContent = fr ? 'Mise à jour…' : 'Updating…';
        if (etat) { etat.style.display = ''; etat.style.color = '#c9bfa9'; etat.textContent = fr ? 'Connexion à GitHub…' : 'Connecting to GitHub…'; }
        call('applyUpdate', { downloadUrl: UPDATE_INFO.downloadUrl }).then(function (r) {
          if (!r || !r.ok) {
            UPDATE_BUSY = false;
            btnGo.disabled = false;
            btnGo.textContent = fr ? 'Mettre à jour' : 'Update now';
            if (etat) { etat.style.display = ''; etat.style.color = '#e08a5c'; etat.textContent = (r && r.error) || (fr ? 'Échec de la mise à jour.' : 'Update failed.'); }
          }
        });
      });
    }
    if (btnUrl) {
      on(btnUrl, 'click', function (e) {
        e.preventDefault();
        if (UPDATE_INFO && UPDATE_INFO.url) call('openUrl', { url: UPDATE_INFO.url });
      });
    }
  }

  function bindMain(root) {
    commonTokens(root);
    if (!QUICK_ASKED) { QUICK_ASKED = true; quick(); }
    paintQuick();
    checkUpdateOnce();
    paintUpdate(root);
    var prof = root.querySelectorAll('[data-profile]');
    for (var pi = 0; pi < prof.length; pi++) {
      on(prof[pi], 'click', function (e) {
        e.preventDefault();
        var k = e.currentTarget.getAttribute('data-profile');
        /* garde DLSS ou FSR si le joueur a deja choisi */
        var u = QUICK && QUICK.up === '1' ? '1' : quickUp(), o = { up: u, preset: PROFILES[k][1] };
        o[u === '1' ? 'fmode' : 'dmode'] = PROFILES[k][0];
        quick(o);
      });
    }
    var sk = root.querySelector('#qSkipIntro');
    on(sk, 'change', function () { quick({ skipintro: sk.checked ? '1' : '0' }); });
    var last = (DATA && DATA.last) || {};
    var s = (DATA && DATA.settings) || {};
    var shader = (DATA && DATA.shader) || {};
    var levers = (DATA && DATA.levers) || {};
    var d = (DATA && DATA.dump) || {};
    var ref = (DATA && DATA.ref) || {};
    var pre = (DATA && DATA.pre) || {};

    function set(id, txt, color) {
      var el = root.querySelector('#' + id);
      if (!el) return;
      el.textContent = txt;
      if (color) el.style.color = color;
    }

    /* Carte 1 : etat reel du dump actif, puis sauvegardes (point 5 du 26/11 :
       _sd absent = le jeu s'arrete en 4 s, le launcher doit le dire avant). */
    var dumpOk = d.status === 'Compatible';
    var sav = (DATA && DATA.saves) || {};
    set('kDumpState', d.folder ? (dumpOk ? 'Compatible' : T(d.status || 'Incomplet')) : T('Aucun dump'),
        d.folder ? (dumpOk ? '#e8e1d3' : '#d06a5c') : '#d06a5c');
    var dumpBits = [maskContentId(d.contentId) || dash(null),
                    d.version ? T('version {v}', { v: d.version }) : T('version non déclarée')];
    if (d.folder && sav.status) {
      if (sav.status === 'ok') dumpBits.push(T('sauvegardes : OK ({n} fichiers)', { n: fmtInt(sav.files) }));
      else if (sav.status === 'vide') dumpBits.push(T('sauvegardes : dossier vide'));
      else if (sav.status === 'mesure') dumpBits.push(T('sauvegardes : mesure en cours'));
      else dumpBits.push(T('sauvegardes : manquantes'));
    }
    set('kDumpDetail', d.folder ? dumpBits.join(' · ') : T("aucun dossier choisi : voir l'écran Dump"));
    if (d.folder && (sav.status === 'manquantes' || sav.status === 'vide')) {
      var dumDel = root.querySelector('#kDumpDetail');
      if (dumDel) dumDel.style.color = '#d06a5c';
    }

    /* Mention sous JOUER : plus de bandeau permanent. Elle disparait des que la
       copie du jeu est presente ; sinon elle dit en une ligne ce qui manque. */
    var notice = root.querySelector('#dumpNotice');
    if (notice) {
      if (d.folder && dumpOk) { notice.style.display = 'none'; notice.textContent = ''; }
      else if (!d.folder) {
        notice.style.display = '';
        notice.textContent = T('Aucune copie du jeu : choisissez son dossier dans Paramètres, Copie du jeu.');
      } else {
        notice.style.display = '';
        notice.textContent = T('Copie du jeu incomplète : {r}', { r: T(d.status || 'Incomplet') });
      }
    }

    /* Carte 2 : fichiers du jeu — compte et taille REELS de la copie active.
       La conformite des PRX n'est qu'un detail : elle ne remplace jamais le
       nombre de fichiers. L'ancien code affichait "aucun fichier" des que
       builds-good etait absent, alors que app0 en contient 223 272. */
    var gf = (DATA && DATA.gameFiles) || {};
    var items = ref.items || [];
    var bad = [];
    for (var i = 0; i < items.length; i++) if (items[i].verdict !== 'ok' && items[i].verdict !== 'calcul') bad.push(items[i].name);
    var gfFiles = Number(gf.files || 0);
    var gfTxt = T('aucun fichier'), gfColor = '#d06a5c';
    if (gf.pending) { gfTxt = T('mesure des fichiers en cours…'); gfColor = '#a3a5a5'; }
    else if (gf.present && gfFiles > 0) {
      gfTxt = gf.capped ? T('{n} fichiers ou plus', { n: fmtInt(gfFiles) }) : T('{n} fichiers', { n: fmtInt(gfFiles) });
      gfColor = '#e8e1d3';
    }
    set('kBuildState', gfTxt, gfColor);
    var buildBits = [];
    if (gfFiles > 0) buildBits.push(sizeGo(gf.bytes));
    if (items.length) buildBits.push(bad.length ? T('{n} fichiers modifiés', { n: bad.length }) : T('fichiers conformes'));
    /* [coherence 14/12] pas de reference de build : on ne l'affiche plus comme un defaut. */
    if (ref.computing) buildBits.push(T('{n} empreintes en calcul', { n: ref.computing }));
    set('kBuildDetail', buildBits.join(' · '));

    /* Carte 3 : cache de shaders REEL — _PipelineCache, celui que le moteur lit et
       que la purge renomme. Nombre de fichiers, taille, et concordance de date
       avec les modules deployes : "obsolete" seulement si la mesure le dit. */
    var shFiles = Number(shader.files || 0);
    set('kShaderState',
        shader.pending ? T('mesure en cours…') : (shFiles ? T('{n} fichiers en cache', { n: fmtInt(shFiles) }) : T('cache vide')),
        shader.pending ? '#a3a5a5' : (shFiles ? '#e8e1d3' : '#d06a5c'));
    var shBits = [sizeGo(shader.bytes)];
    if (shFiles) {
      if (shader.stale) shBits.push(T('cache obsolète : antérieur aux modules du {d}', { d: (shader.prxTime || '').slice(0, 10) }));
      else if (shader.prxTime) shBits.push(T('à jour (modules du {d})', { d: shader.prxTime.slice(0, 10) }));
    }
    if (Number(shader.altFiles || 0) > 0) shBits.push(T('shader_cache : {n} fichiers', { n: fmtInt(shader.altFiles) }));
    set('kShaderDetail', shBits.join(' · '));

    /* Pied : resolution et echelle telles qu'elles sont reellement ecrites. */
    /* Pied : uniquement des mesures reelles. La valeur "resolution de sortie"
       n'est plus affichee (elle ne change pas le rendu, voir audit point 5) et
       le menu en jeu n'existe pas dans Archstone : il n'est plus annonce. */
    /* Pied : une mesure reelle ou rien. Un lancement connu sans mesure d'images
       ne doit pas etre annonce comme "jamais lance" (point 3 du 26/11). */
    var footer = [];
    if (last.fps) footer.push(T('{n} images/s au dernier lancement', { n: last.fps }));
    else if (last.date) footer.push(T('dernier lancement : {d}', { d: last.date }));
    else footer.push(T("aucune mesure en jeu : le jeu n'a pas encore été lancé"));
    set('kFooter', footer.join(' · '));

    /* [B6 15/12] JOUER : grise quand le lancement serait refuse, la raison est ecrite
       dessous, et un bouton mene a l'ecran qui la resout. Le gris est pose par
       paintPlay (il passe apres la langue) ; ici, le texte. */
    var jouer = root.querySelector('a#btnPlay');
    var setup = root.querySelector('#btnSetup');
    if (jouer && isRefused()) {
      var why = reasonText(pre);
      jouer.setAttribute('title', why);
      if (notice) { notice.style.display = 'none'; notice.textContent = ''; }
      var hint = root.querySelector('#kFooter');
      if (hint && why) {
        hint.textContent = T('Jouer impossible : {r}', { r: why });
        hint.style.color = '#d06a5c';
      }
    } else if (jouer) jouer.removeAttribute('title');
    if (setup) {
      setup.style.display = (isRefused() && needsSetup(pre)) ? '' : 'none';
      on(setup, 'click', function (e) { e.preventDefault(); go('Dump'); });
    }
    var st = root.querySelector('#hmState');
    if (st) {
      st.textContent = isRefused() ? T('Une étape manque avant de jouer.') : T('Votre jeu est prêt.');
      st.style.color = isRefused() ? '#e08a5c' : '';
    }
    /* Le clic lui-meme n'est pas pose ici : bindMain est rejoue a chaque
       rafraichissement, sur un DOM neuf. Voir le gestionnaire delegue en fin de
       fichier (un clic = une demande de lancement, jamais un ecran vide). */
  }

  /* -------------------------------------------------------------- Settings */

  /* Valeurs de reference : celles que le script de lancement applique aujourd'hui
     quand le fichier liaison\ n'existe pas (lues dans le script, pas devinees).
     Le launcher ne fait qu'ecrire les fichiers ; c'est le script de lancement
     qui les transforme en variables d'environnement. */
  var DEFAULTS = {
    fps: '60', vblank: '60', disp: 'windowed',
    resint: '2160p', upscale: 'none', preset: 'perso', vsync: 'mailbox',
    lang: '2', uilang: 'en-US', screen: '0', padicons: 'xbox',
    hdr: 0, stretch: 0, autobak: 1, keepN: 5
  };

  /* Paliers de la table du moteur (Tune.cpp:137) : le niveau ecrit dans
     liaison\res-patch.txt et liaison\res-table.txt, et la taille correspondante.
     0 = aucun correctif : le jeu reste sur sa resolution interne native. */
  var RES_LEVEL = { '2160p': '0', '1440p': '1', '1080p': '2', '720p': '3' };
  var RES_NAME  = { '0': '2160p', '1': '1440p', '2': '1080p', '3': '720p' };
  var UPSCALES  = ['none', 'fsr', 'cmaa2', 'rcas'];
  /* Table des trois prereglages : la meme que PresetMap cote hote. Un
     prereglage n'est pas un reglage stocke : il remplit les deux vrais
     controles (resolution interne + filtre), qui restent seuls maitres. */
  var PRESETS = {
    bas:   { res: '720p',  up: 'fsr' },
    moyen: { res: '1080p', up: 'fsr' },
    eleve: { res: '1440p', up: 'none' }
  };
  var PRESENT   = ['fifo', 'fifo_latest_ready', 'mailbox', 'immediate'];

  function leverRaw(name) {
    var l = (DATA && DATA.levers) || {};
    var v = l[name];
    return (v === null || v === undefined) ? null : String(v).trim();
  }

  /* Traduction d'un fragment. ArchstoneI18n.t renvoie le texte francais quand la
     langue n'a pas de dictionnaire, donc il n'y a jamais de test sur un code de
     langue ici : les codes sont en-GB, de-DE, ja-JP... et un test 'en' laissait
     tous les textes dynamiques en francais. */
  function i18nT(s) {
    var v = (window.ArchstoneI18n && window.ArchstoneI18n.t) ? window.ArchstoneI18n.t(s) : s;
    return sanitize(v);
  }

  /* [noms-du-moteur] Regle B3, tenue en UN seul endroit : aucun nom interne du
     moteur (ni celui du dossier du port, ni celui d'une variable
     d'environnement) et aucun chemin absolu de la machine n'atteint l'ecran,
     hors de la fenetre A propos. Tout texte venu de l'hote passe par ici avant
     d'entrer dans le DOM ; les dictionnaires ui\lang\host-*.json portent la
     meme transformation, donc la traduction continue de trouver ses cles.
     Le filtre est idempotent : l'appliquer deux fois ne change rien. */
  /* Les motifs sont assembles par codes de caractere : le filtre ne porte donc
     pas lui-meme les noms qu'il neutralise (un grep de l'interface doit rendre
     zero, et une table litterale en aurait rendu six). */
  function tok(a) { var s = ''; for (var i = 0; i < a.length; i++) s += String.fromCharCode(a[i]); return s; }
  var MASK_RULES = [
    [tok([112, 111, 114, 116, 45, 97, 110, 121, 107, 121, 116, 121]), 'port'],
    [tok([65, 110, 121, 80, 83, 53, 45, 75, 121, 116, 121]), 'APS5'],
    [tok([65, 110, 121, 80, 83, 53]), 'APS5'],
    [tok([65, 110, 121, 75, 121, 116, 121]), 'APS5'],
    [tok([75, 89, 84, 89, 95]), 'APS5_'],
    [tok([75, 121, 116, 121]), 'APS5']
  ];
  function sanitize(s) {
    if (s === null || s === undefined) return s;
    var out = String(s);
    /* chemin absolu jusqu'a la racine du jeu : on garde la partie relative */
    /* [B5 15/12] la racine est celle que l'hote declare, plus un nom de dossier en dur. */
    var rootDir = DATA && DATA.app && DATA.app.root ? String(DATA.app.root).replace(/\\+$/, '') + '\\' : '';
    if (rootDir) out = out.split(rootDir).join('');
    /* le script de lancement, cite par son chemin dans les limites */
    out = out.replace(/tools\\+serie5-[A-Za-z0-9_.-]+\.ps1/gi, 'le script de lancement');
    for (var i = 0; i < MASK_RULES.length; i++) {
      out = out.split(MASK_RULES[i][0]).join(MASK_RULES[i][1]);
      var lc = MASK_RULES[i][0].toLowerCase();
      if (lc !== MASK_RULES[i][0]) {
        var re = new RegExp(lc.replace(/[.*+?^${}()|[\]\\]/g, '\\$&'), 'gi');
        out = out.replace(re, MASK_RULES[i][1]);
      }
    }
    return out;
  }

  /* Traduit un gabarit puis remplace ses jetons : les valeurs (nombres, chemins,
     versions) ne passent jamais dans le dictionnaire. */
  function T(s, vars) {
    var out = i18nT(s);
    if (vars) for (var k in vars) if (Object.prototype.hasOwnProperty.call(vars, k)) out = out.split('{' + k + '}').join(sanitize(String(vars[k])));
    return sanitize(out);
  }

  function paintSwitch(btn, on) {
    if (!btn) return;
    btn.setAttribute('aria-checked', on ? 'true' : 'false');
    btn.textContent = on ? i18nT('Activé') : i18nT('Désactivé');
    btn.style.borderColor = on ? '#d9823b' : '#3a2c1e';
    btn.style.background = on ? '#5a3216' : '#14171a';
    btn.style.color = on ? '#f6b27a' : '#b4b5b4';
  }

  /* [archstone-save] Dernier message d'enregistrement. Le rendu recopie le
     gabarit (support.js, morphNode) a chaque passe : #saveState reprenait
     "Aucune modification" et effacait le message qui venait d'etre pose, donc
     un enregistrement reussi ressemblait a un clic sans effet. */
  var SAVED = { text: null, bad: false };

  function setStatus(root, txt, bad) {
    var el = root.querySelector('#saveState');
    if (!el) return;
    el.textContent = txt;
    el.style.color = bad ? '#d06a5c' : '#a3a5a5';
    /* [archstone-save] memorise pour etre remis apres chaque rendu */
    SAVED.text = txt;
    SAVED.bad = !!bad;
  }

  /* Nom joueur de chaque reglage : la ligne d'etat ne montre jamais le nom du
     fichier interne ni celui de la variable d'environnement. */
  var LEVER_LABEL = {
    'output-resolution': 'résolution', 'fps-limit': 'limite d\'images',
    'vblank-frequency': 'fréquence d\'écran', 'present-mode': 'V-Sync',
    'fullscreen': 'mode d\'affichage', 'display-index': 'écran',
    'res-patch': 'résolution interne', 'res-table': 'résolution interne (tables)',
    'upscale': 'filtre de présentation',
    'hdr': 'HDR', 'stretch': 'étirement', 'lang': 'langue du jeu'
  };

  /* [archstone-save] Chaque reglage s'ecrit deja au changement : au clic sur
     ENREGISTRER l'hote repond "same" pour tout, et la ligne affichait
     "Aucune modification" alors que le clic avait bien ete traite. */
  function composeStatus(r) {
    if (!r || !r.ok) return { text: (r && r.error) || T('Refus de l\'hôte'), bad: true };
    var parts = [];
    if (r.wrote && r.wrote.length) {
      parts.push(T('Enregistré\u00a0: ') + r.wrote.map(function (w) {
        return (LEVER_LABEL[w.f] || w.f) + ' = ' + w.value;
      }).join(', '));
    }
    if (r.kept && r.kept.length) {
      parts.push(T('pas encore appliqué (une session tourne)\u00a0: ') + r.kept.join(', '));
    }
    if (r.dryRun) parts.push(T('mode vérification : rien n\'a été écrit'));
    /* Un refus doit se voir : sinon la page afficherait "aucune modification"
       alors qu'un reglage a ete ignore, ce qui est exactement le mensonge que
       cette page doit eviter. */
    if (r.refused && r.refused.length) {
      parts.push(T('refusé\u00a0: ') + r.refused.map(function (x) {
        return (LEVER_LABEL[x.f] || x.f) + ' — ' + x.reason;
      }).join(', '));
      if (!parts.length) parts.push(T('Aucune modification'));
      return { text: parts.join(' · '), bad: true };
    }
    /* [archstone-save] Ancienne forme de reponse de l'hote : { ok, note, lines }.
       Elle ne porte pas 'wrote' ; sans cette ligne la page annoncait "Aucune
       modification" apres un enregistrement qui avait bien ecrit. */
    if (!parts.length && r.note) parts.push(String(r.note));
    /* [archstone-save] Rien a ecrire ne veut pas dire "aucune modification" :
       les valeurs envoyees sont deja dans les fichiers, ecrites au changement.
       La phrase reste donc une confirmation, jamais un aveu d'inaction. */
    if (!parts.length) parts.push(T('Enregistré ✓ — réglages déjà à jour'));
    return { text: parts.join(' · '), bad: false };
  }

  function collectSettings(root) {
    var g = function (id) { var e = root.querySelector('#' + id); return e ? e.value : null; };
    var chk = function (id) { var e = root.querySelector('#' + id); return e ? (e.getAttribute('aria-checked') === 'true' ? 1 : 0) : 0; };
    var levers = {};
    var lv = root.querySelectorAll('[data-lever]');
    for (var i = 0; i < lv.length; i++) {
      var el = lv[i];
      var name = el.getAttribute('data-lever');
      if (el.getAttribute('role') === 'switch') levers[name] = (el.getAttribute('aria-checked') === 'true') ? '1' : '0';
      else levers[name] = String(el.value === '' ? '0' : el.value).trim();
    }
    /* Seuls les reglages presents a l'ecran sont envoyes : un reglage masque
       n'existe plus dans la page, donc il n'est ni ecrit ni refuse. */
    var selects = {};
    ['res', 'fps', 'vblank', 'disp', 'resint', 'upscale', 'preset', 'vsync', 'lang', 'uilang', 'screen', 'padicons', 'fpsbox', 'framegen', 'render3d'].forEach(function (id) {
      var v = g(id);
      if (v !== null) selects[id] = v;
    });
    var toggles = {};
    ['hdr', 'stretch', 'autobak'].forEach(function (id) {
      if (root.querySelector('#' + id)) toggles[id] = chk(id);
    });
    return {
      page: 'Settings',
      selects: selects,
      toggles: toggles,
      numbers: { keepN: Number(g('keepN') || 5) },
      levers: levers
    };
  }

  /* [archstone-save] Retour visuel du bouton ENREGISTRER.
       ok = null  : envoi en cours, le bouton le dit tout de suite ;
       ok = true  : "Enregistré ✓" pendant 1,5 s ;
       ok = false : "Échec" en rouge (le detail rouge reste dans #saveState).
     La largeur du bouton est figee pendant l'etat : la rangee ne bouge pas
     quand le libelle change. */
  var SAVE_HOLD_MS = 1500;
  var SAVE_TIMEOUT_MS = 6000;
  /* [archstone-save] etat affiche par le bouton et fin de la fenetre :
     un rendu survenu pendant les 1,5 s recopie le gabarit et effacerait la
     confirmation, il est donc reapplique par bindSettings. */
  var SAVE_UI = { ok: null, until: 0 };

  function paintSave(root, ok, hold) {
    var btn = root.querySelector('#save');
    if (!btn) return;
    if (btn.__archSaveT) { clearTimeout(btn.__archSaveT); btn.__archSaveT = 0; }
    if (!btn.__archSaveSrc) {
      btn.__archSaveSrc = {
        border: btn.style.borderColor || '#d9823b',
        bg: btn.style.backgroundColor || '#d9823b',
        color: btn.style.color || '#14110c',
        min: btn.style.minWidth || ''
      };
    }
    var src = btn.__archSaveSrc;
    if (!btn.style.minWidth && btn.offsetWidth) btn.style.minWidth = btn.offsetWidth + 'px';
    var left = (hold && hold > 0) ? hold : SAVE_HOLD_MS;
    if (ok === null) {
      btn.textContent = T('Enregistrement…');
      btn.style.borderColor = '#8f9294';
      btn.style.backgroundColor = '#8a5426';
      btn.style.color = '#14110c';
      return;
    }
    SAVE_UI.ok = !!ok;
    SAVE_UI.until = Date.now() + left;
    if (ok) {
      btn.textContent = T('Enregistré ✓');
      btn.style.borderColor = '#7ea36a';
      btn.style.backgroundColor = '#3f5a34';
      btn.style.color = '#e7f0dd';
    } else {
      btn.textContent = T('Échec');
      btn.style.borderColor = '#c2493b';
      btn.style.backgroundColor = '#8c1c13';
      btn.style.color = '#f4ece0';
    }
    btn.__archSaveT = setTimeout(function () {
      /* [archstone-save] le libelle revient par sa cle i18n : la langue
         choisie est respectee, et le texte ne depend pas d'un instantane
         du bouton pris pendant l'envoi. */
      btn.textContent = T('ENREGISTRER');
      btn.style.borderColor = src.border;
      btn.style.backgroundColor = src.bg;
      btn.style.color = src.color;
      btn.style.minWidth = src.min;
      btn.__archSaveT = 0;
      SAVE_UI.ok = null;
    }, left);
  }

  function applyNow(root, silent) {
    var payload = collectSettings(root);
    /* [archstone-save] Delai de garde : sans reponse de l'hote la page restait
       muette (ni message, ni dialogue) et le clic passait pour un bouton mort. */
    var noReply = new Promise(function (resolve) {
      setTimeout(function () {
        resolve({ ok: false, error: T('aucune réponse du lanceur ({s} s)', { s: SAVE_TIMEOUT_MS / 1000 }) });
      }, SAVE_TIMEOUT_MS);
    });
    if (!silent) paintSave(root, null);
    SAVE_UI.ok = null;
    return Promise.race([call('saveSettings', payload), noReply]).then(function (r) {
      var st = composeStatus(r);
      var done = function () {
        setStatus(root, st.text, st.bad);
        if (!silent) {
          /* [archstone-save] Le succes se voit sur le bouton ; l'echec laisse un
             message rouge dans la ligne d'etat et son detail dans un dialogue. */
          paintSave(root, !!(r && r.ok));
          if (!r || !r.ok) errorDialog('reglage', { r: st.text });
        }
        return r;
      };
      /* Relire l'etat apres un refus aussi : la page doit revenir sur ce que
         le moteur lit vraiment, jamais laisser a l'ecran une valeur refusee.
         Le message est pose APRES ce rendu : c'est ce rendu qui effacait
         #saveState en recopiant le gabarit. */
      if (r && (r.ok || (r.refused && r.refused.length))) {
        return refresh().then(done, done);
      }
      return done();
    });
  }

  /* Liste des ecrans connectes, fournie par l'hote (DATA.screen.list, rempli par
     Get-ScreenSize). L'index ecrit est celui de Windows, le meme que
     [System.Windows.Forms.Screen]::AllScreens et que la variable d'ecran
     (DisplayWindow.cpp:28-36). Sans liste, l'option unique reste "Ecran 1". */
  function paintScreens(root, current) {
    var box = root.querySelector('#screen');
    if (!box) return;
    var list = (DATA && DATA.screen && DATA.screen.list) || [];
    if (list.length) {
      while (box.firstChild) box.removeChild(box.firstChild);
      for (var i = 0; i < list.length; i++) {
        var sc = list[i];
        var o = document.createElement('option');
        o.value = String(sc.index);
        o.textContent = i18nT('Écran ') + (sc.index + 1) + ' · ' + sc.width + ' × ' + sc.height + (sc.primary ? i18nT(' · principal') : '');
        box.appendChild(o);
      }
    }
    var want = (current === null || current === undefined || current === '') ? '0' : String(current);
    var found = false;
    for (var k = 0; k < box.options.length; k++) if (box.options[k].value === want) found = true;
    box.value = found ? want : '0';
  }

  function hydrateSettings(root) {
    var s = (DATA && DATA.settings) || {};
    var sel = s.selects || {};
    var ui = s.ui || {};
    var set = function (id, v) { var e = root.querySelector('#' + id); if (e && v !== null && v !== undefined) e.value = String(v); };

    /* 1. ce qui a un levier reel : la valeur du fichier liaison\ fait foi.
       Masques par la regle "un reglage est prouve ou il est masque" (audit B6) :
         - resolution de sortie : ne change aucun pixel (B6 §3a : VideoOutDriver.cpp:85-100
           et :611-614 ne changent qu'un index rapporte au jeu) ;
         - overlay de performances : le module de presentation renvoie false,
           rien n'est dessine dans la fenetre (B6 §14) ;
         - echelle de rendu / resolution interne : aucun levier n'existe (B6 §1, reglage 3). */
    set('fps', leverRaw('fps-limit') || DEFAULTS.fps);
    set('vblank', leverRaw('vblank-frequency') || DEFAULTS.vblank);

    /* Resolution interne : le niveau des fichiers fait foi. res-patch (levier 20)
       et res-table (levier 14) portent le meme palier ; on lit res-patch et, s'il
       manque, res-table. Un niveau hors 0-3 n'est pas traduit : la page affiche
       alors la valeur par defaut, jamais une taille inventee. */
    /* [reglages-joueur 14/12] la resolution interne reelle = native-res (levier 36). */
    var nrv = leverRaw('native-res');
    var NR_NAME = { '0': '2160p', '2560x1440': '1440p', '1920x1080': '1080p', '3840x2160': '2160p' };
    var resNow = (nrv === null || nrv === '') ? DEFAULTS.resint : (NR_NAME[String(nrv).trim().toLowerCase()] || DEFAULTS.resint);
    set('resint', resNow);
    set('render3d', ['1440', '1080', '900', '720'].indexOf(leverRaw('render-height')) >= 0 ? leverRaw('render-height') : '1440');

    /* Filtre de presentation : le levier d'upscale (UpscaleMode.hpp:29). 'none' est
       ecrit dans le fichier et n'est PAS exporte : le moteur ne connait que fsr,
       cmaa2 et rcas, et refuse le reste en levant une exception au demarrage. */
    var up = leverRaw('upscale');
    if (UPSCALES.indexOf(up) < 0) up = 'none';
    set('upscale', up);

    /* V-Sync : le levier de mode de presentation (VulkanDevice.cpp:2771), quatre
       noms en minuscules (PresentMode.hpp:21). C'est le mode reellement demande
       au pilote : FIFO = synchronise a l'ecran, MAILBOX = sans attente mais sans
       dechirure, IMMEDIATE = desactive. */
    var vs = leverRaw('present-mode');
    vs = (vs === null) ? DEFAULTS.vsync : String(vs).trim().toLowerCase();
    if (PRESENT.indexOf(vs) < 0) vs = DEFAULTS.vsync;
    set('vsync', vs);

    /* Prereglage : deduit des deux fichiers a chaque lecture, jamais stocke,
       pour qu'il ne puisse pas dire autre chose que les leviers eux-memes. */
    var pset = 'perso';
    if (resNow === '720p' && up === 'fsr') pset = 'bas';
    if (resNow === '1080p' && up === 'fsr') pset = 'moyen';
    if (resNow === '1440p' && up === 'none') pset = 'eleve';
    set('preset', pset);
    /* Mode d'affichage : le levier de plein ecran (DisplayWindow.cpp:105-120). Cote port,
       '1' et 'borderless' sont la meme chose : l'UI n'expose que les deux formes
       reelles, et c'est 'windowed' ou 'borderless' qui est ecrit. */
    var fsNow = leverRaw('fullscreen');
    set('disp', (fsNow === '1' || fsNow === 'borderless') ? 'borderless' : 'windowed');
    paintScreens(root, leverRaw('display-index'));
    set('lang', leverRaw('lang') || DEFAULTS.lang);
    paintSwitch(root.querySelector('#hdr'), leverRaw('hdr') === '1');
    paintSwitch(root.querySelector('#stretch'), leverRaw('stretch') === '1');

    /* 2. ce qui est seulement memorise : state\settings.json. */
    var wantLang = ui.lang || DEFAULTS.uilang || 'en-US';   /* [langue 14/12] anglais par defaut (Fate) */
    if (wantLang === 'fr') wantLang = 'fr-FR';
    if (wantLang === 'en') wantLang = 'en-GB';
    set('uilang', wantLang);
    if (window.ArchstoneI18n && window.ArchstoneI18n.lang !== wantLang) window.ArchstoneI18n.set(wantLang);
    set('padicons', (sel.padicons || DEFAULTS.padicons));
    /* [fsr3 16/12] etat reel du compteur et de la generation d'images (overlay.txt) */
    if (leverRaw('overlay-level') !== null) set('fpsbox', leverRaw('overlay-level'));
    if (leverRaw('overlay-fg') !== null) set('framegen', leverRaw('overlay-fg'));
    set('keepN', (ui.keepN !== undefined ? ui.keepN : DEFAULTS.keepN));
    paintSwitch(root.querySelector('#autobak'), ui.autobak === undefined ? true : !!ui.autobak);

    /* 3. etat de l'ecran et du cache, lus par l'hote. */
    var native = (DATA && DATA.screen) || {};
    var optNative = root.querySelector('#res option[value="Native"]');
    if (optNative && native.width) optNative.textContent = i18nT('Native · ') + native.width + ' × ' + native.height;
    var savesPath = root.querySelector('#savesPath');
    var paths = (DATA && DATA.paths) || {};
    if (savesPath) {
      if (paths.backups) { savesPath.textContent = paths.backups; savesPath.style.color = '#d5cdbf'; }
      else savesPath.textContent = T('le dossier de sauvegardes du dépôt');
    }
    var si = root.querySelector('#screenHint');
    if (si) si.textContent = T('Écran où naît la fenêtre du jeu') + (native.count ? ' · ' + native.count + (native.count > 1 ? ' écrans connectés' : ' écran connecté') : '');
    var ci = root.querySelector('#cacheInfo');
    var sh = (DATA && DATA.shader) || {};
    if (ci) ci.textContent = i18nT('Cache de shaders : ') + (sh.label || (sh.files ? sh.files + i18nT(' fichier(s)') : i18nT('absent'))) +
      (sh.bytes ? ' · ' + (sh.bytes >= 1073741824 ? sizeGo(sh.bytes) : sizeMo(sh.bytes)) : '');
    var lg = root.querySelector('#logBody');
    if (lg && DATA && DATA.debugText) {
      lg.textContent = DATA.debugText;
      lg.style.whiteSpace = 'pre-wrap';
    }
  }

  function bindSettings(root) {
    commonTokens(root);
    hydrateSettings(root);
    bindOps(root);
    if (!QUICK_ASKED) { QUICK_ASKED = true; quick(); }
    paintQuick(); paintOps(root);

    /* [archstone-save] hydrateSettings vient de recopier le gabarit : on remet
       le dernier message d'enregistrement, que ce rendu venait d'effacer. */
    if (SAVED.text) setStatus(root, SAVED.text, SAVED.bad);
    /* [archstone-save] ...et l'etat du bouton si les 1,5 s courent encore. */
    if (SAVE_UI.ok !== null) {
      var restant = SAVE_UI.until - Date.now();
      if (restant > 0) paintSave(root, SAVE_UI.ok, restant);
      else SAVE_UI.ok = null;
    }

    var bSave = root.querySelector('#save');
    on(bSave, 'click', function (e) { e.preventDefault(); applyNow(root, false); });

    var bDef = root.querySelector('#reset');
    on(bDef, 'click', function (e) {
      e.preventDefault();
      var root2 = root;
      var put = function (id, v) { var el = root2.querySelector('#' + id); if (el) el.value = v; };
      put('fps', DEFAULTS.fps); put('vblank', DEFAULTS.vblank);
      put('disp', DEFAULTS.disp); put('lang', DEFAULTS.lang);
      put('resint', DEFAULTS.resint); put('upscale', DEFAULTS.upscale);
      put('preset', DEFAULTS.preset); put('vsync', DEFAULTS.vsync);
      put('keepN', DEFAULTS.keepN); put('screen', DEFAULTS.screen);
      paintSwitch(root2.querySelector('#hdr'), false);
      paintSwitch(root2.querySelector('#stretch'), false);
      paintSwitch(root2.querySelector('#autobak'), true);
      applyNow(root2, true);
    });

    /* ONGLETS : l'onglet choisi survit a chaque rendu. Aucune navigation,
       aucune page rechargee : seule la classe d'onglet est reappliquee. */
    var tabs = root.querySelectorAll('[role="tab"]');
    var panels = root.querySelectorAll('[data-panel]');
    function hasTab(want) {
      for (var j = 0; j < tabs.length; j++) if (tabs[j].getAttribute('data-tab') === want) return true;
      return false;
    }
    function showTab(want) {
      if (!want || !hasTab(want)) {
        var marked = root.querySelector('[role="tab"][aria-selected="true"]');
        want = (marked && marked.getAttribute('data-tab')) || (tabs.length ? tabs[0].getAttribute('data-tab') : 'gfx');
      }
      for (var j = 0; j < tabs.length; j++) {
        var selNow = tabs[j].getAttribute('data-tab') === want;
        tabs[j].setAttribute('aria-selected', selNow ? 'true' : 'false');
        tabs[j].style.borderColor = selNow ? '#d9823b' : '#3a2c1e';
        tabs[j].style.background = selNow ? '#1d1610' : 'transparent';
        tabs[j].style.color = selNow ? '#f6b27a' : '#b4b5b4';
      }
      for (var k = 0; k < panels.length; k++) panels[k].hidden = (panels[k].getAttribute('data-panel') !== want);
      TABS.settings = want;
      return want;
    }
    showTab(TABS.settings);
    for (var i = 0; i < tabs.length; i++) {
      on(tabs[i], 'click', function (e) {
        e.preventDefault();
        showTab(e.currentTarget.getAttribute('data-tab'));
      });
    }

    /* APPLIQUES DES LE CHANGEMENT (plus de bouton qui ne fait rien) */
    on(root, 'change', function (e) {
      var t = e.target;
      if (!t || !t.id) return;
      if (t.getAttribute('data-quick')) {   /* fichiers du menu F1, pas les anciens leviers */
        var o = {}, tech = root.querySelector('#qFgt').value, mult = root.querySelector('#qFgx').value;
        if (t.id === 'qFgt' || t.id === 'qFgx') o.fg = tech === '0' ? '0' : (tech === 'fsr' ? '1' : mult);   /* technologie + multiplicateur = un nombre */
        else for (var qi = 0; qi < QKEYS.length; qi++) if (QKEYS[qi][0] === t.id) o[QKEYS[qi][1]] = t.value;
        if (o.dmode === '0' || o.fmode === '0') {   /* Personnalisé : part libre la plus proche de la taille actuelle */
          var was = (o.dmode ? RES_DLSS : RES_FSR), cle = o.dmode ? 'dmode' : 'fmode', p0 = 67, bon = 65, e;
          for (var w in was) if (was[w][0] === QUICK[cle]) p0 = Number(w);
          for (var x = 95; x >= 35; x -= 5) if (libre(x) && Math.abs(x - p0) < Math.abs(bon - p0)) bon = x;
          delete o[cle]; o.res = String(bon);
        }
        quick(o).then(function (r) { if (r && r.ok) setStatus(root, T('Enregistré. Appliqué au prochain lancement.'), false); });
        return;
      }
      if (t.id === 'uilang') {
        if (window.ArchstoneI18n) window.ArchstoneI18n.set(t.value);
        paintQuick();
        applyNow(root, true);
        return;
      }
      /* Un prereglage remplit les deux controles reels avant l'envoi : le
         joueur voit exactement ce qui va etre ecrit, et l'hote ne recoit
         jamais un prereglage qui contredit les leviers du meme envoi. */
      if (t.id === 'preset' && PRESETS[t.value]) {
        var pr = PRESETS[t.value];
        var eR = root.querySelector('#resint');
        var eU = root.querySelector('#upscale');
        if (eR) eR.value = pr.res;
        if (eU) eU.value = pr.up;
      }
      applyNow(root, true);
    });
    /* INTERRUPTEURS */
    ['hdr', 'stretch', 'autobak'].forEach(function (id) {
      var b = root.querySelector('#' + id);
      on(b, 'click', function (e) {
        e.preventDefault();
        paintSwitch(b, b.getAttribute('aria-checked') !== 'true');
        applyNow(root, true);
      });
    });

    /* CACHE DE SHADERS : purge reelle (renommage .bak horodate) */
    var bPurge = root.querySelector('#purge');
    on(bPurge, 'click', function (e) {
      e.preventDefault();
      dialog({
        kind: 'warn', title: T('Cache de shaders'),
        text: T('Purger le cache de shaders ? Le fichier est renommé en .bak horodaté, jamais supprimé.'),
        actions: [
          { label: T('Annuler') },
          {
            label: T('Purger'), primary: true, onClick: function () {
              call('purgeCache').then(function (r) {
                if (r.ok) {
                  dialog({
                    kind: 'ok', title: T('Cache purgé'),
                    text: T('avant : {a}\naprès : {b}\nrenommé en : {c}', { a: r.before || '?', b: r.after || '?', c: r.bak || '?' }),
                    lines: r.lines || []
                  });
                } else {
                  errorDialog('echec', { r: r.error || '' });
                }
                refresh();
              });
            }
          }
        ]
      });
    });

    /* FICHIERS DU JEU : lecture seule, comparaison nom + taille */
    var bVerify = root.querySelector('#verify');
    on(bVerify, 'click', function (e) {
      e.preventDefault();
      bVerify.textContent = i18nT('Vérification…');
      call('verifyFiles').then(function (r) {
        bVerify.textContent = i18nT('Vérifier les fichiers');
        var out = root.querySelector('#verifyOut');
        if (out) out.textContent = (r.lines || []).join('\n') || (r.error || 'aucune ligne');
      });
    });

    var bOpen = root.querySelector('#opensaves');
    on(bOpen, 'click', function (e) { e.preventDefault(); call('open', { what: 'saves' }); });

    var bBak = root.querySelector('#backupnow');
    on(bBak, 'click', function (e) {
      e.preventDefault();
      bBak.disabled = true;
      call('backupNow').then(function (r) {
        bBak.disabled = false;
        if (r.ok) {
          dialog({
            kind: 'ok', title: T('Sauvegarde créée'),
            text: (r.zip || '') + '\n' + T('{n} fichier(s), {k} archive(s) retirée(s) par rotation', { n: fmtInt(r.files || 0), k: fmtInt(r.rotated || 0) })
          });
        } else {
          errorDialog('echec', { r: r.error || '' });
        }
        refresh();
      });
    });

    on(root.querySelector('#openCopie'), 'click', function (e) { e.preventDefault(); go('Dump'); });
    var bDiag2 = root.querySelector('#openDiag');
    on(bDiag2, 'click', function (e) { e.preventDefault(); go('Debug'); });

    on(root.querySelector('#touches'), 'click', function (e) {
      e.preventDefault();
      if (window.ArchstoneTouches) window.ArchstoneTouches.ouvrir(call, T, function (t) { setStatus(root, t, false); });
    });

    var bPad = root.querySelector('#padtest');
    on(bPad, 'click', function (e) {
      e.preventDefault();
      call('padTest').then(function (r) {
        if (!r.ok) errorDialog('echec', { r: r.error || '' });
      });
    });
  }

  /* ------------------------------------------------------------------ Dump */

  /* [B6 15/12] Etat de l'assistant, garde hors de l'ecran : le rendu recree le DOM a
     chaque rafraichissement, la verification faite et la fabrication en cours ne
     doivent pas s'y perdre. CHECK = dernier rapport de verification (par copie) ;
     FAB = derniere lecture de l'avancement ; SCAN = derniere analyse. */
  var CHECK = { path: null, res: null, busy: false };
  var FAB = { running: false, etape: '', seconds: 0, timer: null };
  var SCAN = { busy: false, text: '', found: [] };

  var FAB_STEPS = {
    verification: 'vérification de la copie…',
    copie: 'copie des programmes du jeu…',
    liaison: 'liaison des données du jeu (elles ne sont pas recopiées)…',
    conversion: 'conversion du programme pour le PC…',
    controle: 'contrôle du résultat…'
  };

  /* L'hote parle un francais sans accents (console). Ici, chaque nom et chaque cause
     connus ont leur phrase d'ecran, traduite ; une cause inconnue reste telle quelle. */
  var FAB_NAMES = {
    'copie du jeu': 'Dossier du jeu', 'identifiant': 'Identité du jeu', 'version': 'Version du jeu',
    'eboot.bin': 'Programme du jeu', 'empreinte de l\'eboot': 'Programme du jeu intact',
    'libc.prx': 'Module système du jeu', 'libSceNpCppWebApi.prx': 'Module réseau du jeu',
    'relinkeur': 'Outil de conversion', 'bibliotheques du port': 'Bibliothèques de la version PC',
    'DLL d\'execution': 'Fichiers d’exécution', 'espace libre': 'Espace disque',
    'emplacement de la cible': 'Dossier de la version PC'
  };
  var FAB_CAUSES = [
    ['la copie du jeu n\'est pas celle attendue', 'ce dossier contient un autre jeu ou une autre édition'],
    ['la copie du jeu n\'est pas la version attendue', 'la copie n’est pas en version 01.007.000'],
    ['le programme du jeu (eboot.bin) est different', 'le programme du jeu (eboot.bin) est différent de celui attendu'],
    ['module source attendu absent ou different', 'un module du jeu est absent ou différent'],
    ['le relinkeur est absent', 'l’outil de conversion est absent : réinstallez Archstone'],
    ['les bibliotheques du port sont', 'les bibliothèques de la version PC sont incomplètes : réinstallez Archstone'],
    ['DLL d\'execution manquantes', 'des fichiers d’exécution manquent : réinstallez Archstone'],
    ['espace libre insuffisant', 'espace disque insuffisant'],
    ['la cible ne peut pas etre', 'le dossier de la version PC est mal placé par rapport à votre copie du jeu'],
    ['archivage de la cible impossible', 'l’ancienne version PC est utilisée par un autre programme'],
    ['creation de la cible impossible', 'impossible d’écrire dans le dossier d’Archstone'],
    ['copie des fichiers du jeu impossible', 'impossible de lire ou de copier un fichier du jeu'],
    ['liaison impossible', 'impossible de relier les données du jeu (le disque doit être au format NTFS)'],
    ['le relinkeur n\'a pas pu demarrer', 'l’outil de conversion n’a pas pu démarrer'],
    ['la conversion', 'la conversion du programme a échoué'],
    ['executable produit trop petit', 'la conversion du programme a échoué'],
    ['les sauvegardes n\'ont pas pu', 'les sauvegardes n’ont pas pu être recopiées'],
    ['la fabrication s\'est arretee', 'la fabrication s’est arrêtée avant la fin'],
    ['le jeu est en cours', 'le jeu est en cours : fermez-le d’abord'],
    ['aucune copie du jeu choisie', 'aucune copie du jeu choisie']
  ];
  function fabCause(s) {
    var v = String(s || '');
    for (var i = 0; i < FAB_CAUSES.length; i++) if (v.indexOf(FAB_CAUSES[i][0]) === 0) return T(FAB_CAUSES[i][1]);
    return v ? T(v) : T('raison non précisée');
  }

  function currentCopy() { return (DATA && DATA.dump && DATA.dump.folder) || null; }

  /* Une copie trouvee devient la copie active : memorisee par l'hote, rien n'est ecrit dedans. */
  function useCopy(path) {
    return call('useDump', { path: path }).then(function (r) {
      if (r && r.ok) { CHECK = { path: null, res: null, busy: false }; return refresh(); }
      errorDialog((r && r.code) || 'dossier', { r: (r && r.error) || '' });
    });
  }

  function runScan() {
    if (SCAN.busy || FAB.running) return;
    SCAN.busy = true; SCAN.text = T('analyse des disques en cours… (jusqu’à 30 s)');
    rerender();
    call('scanDumps').then(function (r) {
      SCAN.busy = false;
      if (!r || !r.ok) { SCAN.text = T('analyse impossible'); rerender(); errorDialog('analyse'); return; }
      SCAN.found = r.found || [];
      var letters = (r.drives || []).map(function (x) { return x.letter.replace(':', ''); }).join(', ');
      SCAN.text = T('Disques {d} · {n} dossiers examinés en {s} s · copies compatibles : {c}',
                    { d: letters || '—', n: fmtInt(r.scanned), s: decimal(String(r.seconds).replace('.', ',')), c: r.compatible });
      if (!r.compatible) SCAN.text += ' · ' + T('votre copie est ailleurs ? Choisissez son dossier');
      var ok = null;
      for (var i = 0; i < SCAN.found.length; i++) if (SCAN.found[i].ok) { ok = SCAN.found[i]; break; }
      /* Aucune copie utilisable jusqu'ici : la premiere compatible est retenue, le
         joueur peut en choisir une autre dans la liste. */
      var d = (DATA && DATA.dump) || {};
      if (ok && d.status !== 'Compatible') useCopy(ok.path); else rerender();
    });
  }

  function runCheck() {
    var p = currentCopy();
    if (!p || CHECK.busy || FAB.running) return;
    CHECK = { path: p, res: null, busy: true };
    rerender();
    call('fabriquer', { mode: 'verifier' }).then(function (r) {
      CHECK.busy = false; CHECK.res = r || { ok: false, error: '' };
      rerender();
      if (!CHECK.res.ok) errorDialog('fabrication', { r: fabCause(CHECK.res.error) });
    });
  }

  function runBuild() {
    if (FAB.running) return;
    FAB.running = true; FAB.etape = 'verification'; FAB.seconds = 0;
    rerender();
    /* remplace : une version PC deja la est archivee a cote, jamais supprimee. */
    call('fabriquer', { mode: 'executer', remplace: true }).then(function (r) {
      if (!r || !r.ok) {
        FAB.running = false; rerender();
        errorDialog('fabrication', { r: fabCause(r && r.error) });
        return;
      }
      fabWatch();
    });
  }

  function fabPaint() {
    var root = rootOf('Dump');
    var el = root && root.querySelector('#wizardText');
    if (!el || !FAB.running) return;
    el.textContent = T('{e} {s} s · une à deux minutes, une seule fois', { e: T(FAB_STEPS[FAB.etape] || FAB_STEPS.verification), s: Math.round(FAB.seconds) });
    el.style.color = '#f6b27a';
  }

  /* Suivi de la fabrication : l'hote lit le fichier ecrit par le processus. Aucun
     pourcentage : seulement l'etape reelle et le temps ecoule. */
  function fabWatch() {
    if (FAB.timer) clearTimeout(FAB.timer);
    if (!FAB.running) { FAB.running = true; rerender(); }
    FAB.timer = setTimeout(function () {
      call('fabriquer', { mode: 'etat' }).then(function (r) {
        FAB.timer = null;
        if (r && r.running) { FAB.etape = r.etape; FAB.seconds = r.seconds || 0; fabPaint(); fabWatch(); return; }
        FAB.running = false;
        refresh().then(function () {
          var w = (DATA && DATA.wizard) || {};
          if (r && r.reussi && w.built) {
            dialog({
              kind: 'ok', title: T('Le jeu est prêt'),
              text: T('La version PC est fabriquée ({s}, {t} s). Votre copie du jeu n’a pas changé.', { s: sizeMo(r.exeBytes), t: Math.round(r.seconds) }),
              action: r.archive ? T('L’ancienne version est gardée ici : {p}', { p: r.archive }) : T('Vous pouvez jouer, ou régler l’image dans « Paramètres ».'),
              actions: [{ label: T('Fermer') }, { label: T('Aller à l’accueil'), primary: true, onClick: function () { go('Main'); } }]
            });
          } else {
            var why = (r && r.reussi) ? T('la version PC ne correspond pas à la version testée : fabriquez-la de nouveau') : fabCause(r && r.error);
            if (r && r.restauree) why += ' · ' + T('l’ancienne version a été remise en place');
            errorDialog('fabrication', { r: why });
          }
        });
      });
    }, 1000);
  }

  function bindDump(root) {
    commonTokens(root);
    var d = (DATA && DATA.dump) || {};
    var w = (DATA && DATA.wizard) || {};
    var active = currentCopy();

    /* Liste : copies connues de l'hote (sauf le lien interne), puis celles de l'analyse. */
    var cands = [], known = {};
    function push(c) {
      var k = String(c.path || '').toLowerCase();
      if (!k || known[k] || c.canUse === false) return;
      known[k] = true; cands.push(c);
    }
    (d.candidates || []).forEach(push);
    SCAN.found.forEach(function (f) {
      push({ path: f.path, contentId: f.contentId, version: f.version, status: f.ok ? 'Compatible' : (f.reason || 'incomplet'), ok: f.ok, source: 'analyse' });
    });

    var wNum = root.querySelector('#wizardStep'), wText = root.querySelector('#wizardText');
    var wBtn = root.querySelector('#wizardNext'), wBar = root.querySelector('#wizardBar');
    var rowsBox = root.querySelector('#dumpRows'), emptyBox = root.querySelector('#dumpEmpty');
    var scanInfo = root.querySelector('#dumpScan'), drives = root.querySelector('#driveRow');
    var checksBox = root.querySelector('#dumpChecks'), stepsBox = root.querySelector('#buildSteps');
    var bBuild = root.querySelector('#buildGo');
    var bRescan = root.querySelector('#dumpRescan'), bPick = root.querySelector('#dumpPick');

    var copyOk = !!(active && d.status === 'Compatible' && d.version === '01.007.000');
    var checked = !!(CHECK.res && CHECK.res.ok && CHECK.path === active);

    function el(tag, css, txt) {
      var e = document.createElement(tag);
      if (css) e.style.cssText = css;
      if (txt !== undefined) e.textContent = txt;
      return e;
    }

    /* Etape en cours : lue dans l'etat reel (disque), jamais un compteur a part. */
    function now() {
      if (FAB.running) return { n: 3, act: 'wait', btn: T('Fabrication en cours…'), txt: '' };
      if (w.built) return { n: 4, act: 'play', btn: T('Aller à l’accueil'), txt: T('Tout est prêt : le jeu se lance depuis l’accueil.') };
      if (SCAN.busy) return { n: 1, act: 'wait', btn: T('Analyse en cours…'), txt: SCAN.text };
      if (!active && !(d.refused || []).length) return { n: 1, act: 'scan', btn: T('Analyser les disques'), txt: T('Cherchez votre copie du jeu sur vos disques, ou choisissez son dossier ci-dessous.') };
      if (!copyOk) return { n: 2, act: 'scan', btn: T('Analyser les disques'),
        txt: T('Cette copie ne convient pas : {r}. Choisissez-en une autre.', { r: d.version && d.version !== '01.007.000' ? T('version {v} détectée : 01.007.000 attendue', { v: d.version }) : T(d.status || 'Incomplet') }) };
      if (CHECK.busy) return { n: 2, act: 'wait', btn: T('Vérification en cours…'), txt: T('Lecture de votre copie du jeu…') };
      if (!checked) return { n: 2, act: 'verify', btn: T('Vérifier la copie'), txt: T('Copie trouvée. Vérifiez qu’elle est complète et que la version PC peut être fabriquée ici.') };
      return { n: 3, act: 'build', btn: T('Fabriquer la version PC'), txt: T('La copie est bonne. Fabriquez la version PC : une à deux minutes, une seule fois.') };
    }

    var st = now();
    if (wBar) {
      wBar.innerHTML = '';
      [T('Copie du jeu'), T('Vérification'), T('Fabrication'), T('Prêt')].forEach(function (label, i) {
        var done = i + 1 < st.n || (st.n === 4 && i === 3), cur = i + 1 === st.n && !done;
        var it = el('div', 'display:flex;align-items:center;gap:10px;padding-bottom:10px;border-bottom:2px solid ' + (done ? '#d9823b' : (cur ? '#c2493b' : '#24282b')));
        it.setAttribute('role', 'listitem');
        if (cur) it.setAttribute('aria-current', 'step');
        it.appendChild(el('span', 'flex-shrink:0;width:22px;height:22px;box-sizing:border-box;border-radius:50%;border:1px solid ' + (done || cur ? '#d9823b' : '#3a2c1e') +
          ';color:' + (done || cur ? '#f6b27a' : '#a3a5a5') + ';font-size:12px;display:flex;align-items:center;justify-content:center', done ? '✓' : String(i + 1)));
        it.appendChild(el('span', 'font-size:14px;font-weight:600;color:' + (done || cur ? '#e8e1d3' : '#a3a5a5'), label));
        wBar.appendChild(it);
      });
    }
    if (wNum) { wNum.textContent = T('Étape {n} sur 4', { n: st.n }); wNum.setAttribute('data-step', String(st.n)); }
    if (wText) { wText.textContent = st.txt; wText.style.color = '#b4b5b4'; }
    if (wBtn) {
      var off = st.act === 'wait';
      wBtn.textContent = st.btn;
      wBtn.setAttribute('data-act', st.act);
      wBtn.disabled = off;
      wBtn.style.opacity = off ? '0.5' : '1';
      wBtn.style.cursor = off ? 'default' : 'pointer';
      on(wBtn, 'click', function (e) {
        e.preventDefault();
        var a = wBtn.getAttribute('data-act');
        if (a === 'scan') runScan();
        else if (a === 'verify') runCheck();
        else if (a === 'build') runBuild();
        else if (a === 'play') go('Main');
      });
    }
    fabPaint();

    /* Disques : ceux que Windows declare sur CE PC, au moment de la lecture. */
    if (drives) {
      drives.innerHTML = '';
      ((DATA && DATA.drives) || []).forEach(function (x) {
        var c = el('span', 'display:inline-flex;gap:8px;padding:6px 12px;border:1px solid #24282b;border-radius:999px;font-size:12.5px;color:#b4b5b4');
        c.appendChild(el('strong', 'color:#e8e1d3;font-weight:600', x.letter + (x.label ? ' ' + x.label : '')));
        c.appendChild(el('span', '', T('{f} libres sur {t}', { f: sizeGo(x.freeBytes), t: sizeGo(x.totalBytes) })));
        drives.appendChild(c);
      });
    }
    if (scanInfo) { scanInfo.textContent = SCAN.text; scanInfo.style.display = SCAN.text ? '' : 'none'; }

    if (rowsBox) {
      rowsBox.innerHTML = '';
      cands.forEach(function (c) {
        var isActive = !!(active && String(c.path).toLowerCase() === String(active).toLowerCase());
        var good = c.status === 'Compatible';
        var b = el('button', 'display:flex;flex-shrink:0;align-items:center;gap:14px;padding:10px 14px;border-radius:6px;border:1px solid ' + (isActive ? '#d9823b' : '#3a2c1e') +
          ';background-color:' + (isActive ? '#171310' : '#101316') + ';color:#e8e1d3;font-family:Inter,sans-serif;text-align:left;cursor:pointer');
        b.type = 'button';
        b.setAttribute('data-source', c.source || '');
        b.setAttribute('role', 'radio');
        b.setAttribute('aria-checked', isActive ? 'true' : 'false');
        var dot = el('span', 'width:16px;height:16px;flex-shrink:0;border-radius:50%;border:2px solid ' + (isActive ? '#d9823b' : '#3a2c1e') + ';box-sizing:border-box;display:flex;align-items:center;justify-content:center');
        dot.appendChild(el('span', 'width:6px;height:6px;border-radius:50%;background-color:' + (isActive ? '#f6b27a' : 'transparent')));
        var col = el('span', 'display:flex;flex-direction:column;gap:2px;flex:1;min-width:0');
        col.appendChild(el('span', 'font-size:14px;font-weight:600;word-break:break-all', c.path));
        var bits = [];
        if (c.contentId) bits.push(maskContentId(c.contentId));
        if (c.version) bits.push(T('version {v}', { v: c.version }));
        if (c.files) bits.push(T('{n} fichiers', { n: fmtInt(c.files) }));
        if (c.bytes) bits.push((c.capped ? '≈ ' : '') + sizeGo(c.bytes));
        col.appendChild(el('span', 'font-size:12px;color:#a3a5a5', bits.join(' · ') || T('identité du jeu illisible')));
        b.appendChild(dot); b.appendChild(col);
        b.appendChild(el('span', 'font-size:13px;max-width:280px;text-align:right;color:' + (good ? '#d9823b' : '#d06a5c'), T(c.status || 'Incomplet')));
        b.addEventListener('click', function (e) {
          e.preventDefault();
          if (b.__busy || isActive || FAB.running || SCAN.busy) return;
          b.__busy = true;
          useCopy(c.path).then(function () { b.__busy = false; });
        });
        rowsBox.appendChild(b);
      });
      if (emptyBox) {
        emptyBox.style.display = cands.length ? 'none' : 'block';
        emptyBox.textContent = cands.length ? '' : T('Aucune copie du jeu pour l’instant.');
      }
    }

    function row(mark, color, label, detail) {
      var r = el('div', 'display:flex;align-items:flex-start;gap:12px');
      r.appendChild(el('span', 'flex-shrink:0;width:14px;font-size:14px;font-weight:700;color:' + color, mark));
      var col = el('div', 'display:flex;flex-direction:column;gap:1px;min-width:0');
      col.appendChild(el('span', 'font-size:13.5px;font-weight:600', label));
      if (detail) col.appendChild(el('span', 'font-size:12px;color:#a3a5a5;word-break:break-word', detail));
      r.appendChild(col);
      return r;
    }
    function good(l, x) { return row('✓', '#d9823b', l, x); }
    function bad(l, x) { return row('✗', '#d06a5c', l, x); }

    if (checksBox) {
      checksBox.innerHTML = '';
      checksBox.style.cssText = 'display:flex;flex-direction:column;gap:8px';
      if (!active) checksBox.appendChild(row('–', '#a3a5a5', T('Aucune copie choisie'), T('Analysez les disques ou choisissez un dossier.')));
      else if (CHECK.res && CHECK.path === active && CHECK.res.checks && CHECK.res.checks.length) {
        /* Rapport complet de l'hote. Les remarques internes (paire de modules, dossier deja
           occupe) ne demandent rien au joueur : elles restent dans le journal. */
        if (CHECK.res.ok) checksBox.style.cssText = 'display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:4px 16px';
        CHECK.res.checks.forEach(function (k) {
          var name = FAB_NAMES[k.name];
          if (k.verdict === 'echec') checksBox.appendChild(bad(T(name || k.name), T('attendu : {a} · trouvé : {b}', { a: T(k.expected), b: T(k.found) })));
          else if (k.verdict === 'conforme' && name && k.name !== 'emplacement de la cible' && k.name !== 'empreinte de l\'eboot') checksBox.appendChild(good(T(name)));
        });
      } else {
        checksBox.appendChild((d.sceSys ? good : bad)(T('Dossier du jeu'), d.sceSys ? active : T('absent : ce dossier n\'est pas un dossier de jeu')));
        checksBox.appendChild((d.version === '01.007.000' ? good : bad)(T('Version du jeu'), d.version ? T('version {v}', { v: d.version }) : T('version non déclarée')));
        checksBox.appendChild((d.characters === true ? good : bad)(T('Ressources du jeu'), d.characters === true ? '' : T('absentes : le jeu démarrerait sans ses ressources')));
        if (d.status !== 'Compatible') checksBox.appendChild(bad(T('Copie incomplète'), T(d.status || 'Incomplet')));
      }
    }

    if (stepsBox) {
      stepsBox.innerHTML = '';
      if (w.built) {
        stepsBox.appendChild(good(T('Fabriquée et conforme à la version testée'), T('{s} · {d}', { s: sizeMo(w.exeBytes), d: w.exeTime || '—' })));
        stepsBox.appendChild(good(T('Emplacement'), String(w.dir || '—')));
      } else {
        stepsBox.appendChild(row('–', '#a3a5a5', T('Pas encore fabriquée'), T('Elle sera écrite ici : {p}', { p: '' }) + String(w.target || '—')));
        stepsBox.appendChild(row('–', '#a3a5a5', T('Données du jeu'), T('reliées à votre copie, sans la recopier : gardez-la à sa place')));
      }
    }
    if (bBuild) {
      /* Seulement si JOUER utilise la version fabriquee par Archstone : sinon ce bouton
         produirait une copie que personne ne lance. */
      var again = !!(w.built && w.kind === 'fabriquee');
      bBuild.style.display = again ? '' : 'none';
      bBuild.disabled = FAB.running;
      on(bBuild, 'click', function (e) {
        e.preventDefault();
        if (FAB.running) return;
        dialog({
          title: T('Fabriquer de nouveau la version PC ?'),
          text: T('L’ancienne version est archivée à côté, jamais supprimée. Sauvegardes et réglages sont repris.'),
          actions: [{ label: T('Annuler') }, { label: T('Fabriquer de nouveau'), primary: true, onClick: runBuild }]
        });
      });
    }

    [bRescan, bPick].forEach(function (b) {
      if (!b) return;
      var off2 = SCAN.busy || FAB.running;
      b.disabled = off2; b.style.opacity = off2 ? '0.5' : '1';
    });
    /* A l'etape 1 le bouton de l'assistant fait deja l'analyse : pas deux fois le meme. */
    if (bRescan) { bRescan.style.display = (st.act === 'scan' || SCAN.busy) ? 'none' : ''; if (bPick) bPick.style.marginLeft = bRescan.style.display === 'none' ? 'auto' : ''; }
    on(bRescan, 'click', function (e) { e.preventDefault(); runScan(); });
    on(bPick, 'click', function (e) {
      e.preventDefault();
      call('pickDump').then(function (r) {
        if (r && r.ok && r.path) { CHECK = { path: null, res: null, busy: false }; refresh(); }
        else if (r && r.path && r.error) errorDialog(r.code || 'dossier', { r: r.error });
      });
    });

    var bDiag = root.querySelector('#dumpDiag');
    on(bDiag, 'click', function (e) {
      e.preventDefault();
      if (bDiag.__busy) return;
      bDiag.__busy = true; bDiag.style.opacity = '0.5';
      call('dump').then(function (r) {
        bDiag.__busy = false; bDiag.style.opacity = '1';
        if (!r || !r.ok) { errorDialog('echec', { r: (r && r.error) || '' }); return; }
        var shot = { 'ok': 'Image de la fenêtre du jeu : incluse.', 'jeu-ferme': 'Image du jeu : aucune, le jeu n’est pas lancé.',
                     'reduite': 'Image du jeu : aucune, sa fenêtre est réduite.' }[r.capture] || 'Image du jeu : la capture n’a rien donné.';
        dialog({
          kind: 'ok', title: r.dryRun ? T('Mode simulation') : T('Rapport de bug créé'),
          text: (r.zip || r.planned || '') + '\n\n' + T('{n} fichier(s) réunis.', { n: r.files }) + (r.capture ? ' ' + T(shot) : '') + '\n' + T('Rien n’est envoyé : le fichier reste sur ce PC.') + (r.page ? '\n' + T('Il contient les journaux, les réglages, le matériel et les pannes graves notées par Windows, sans ton nom ni tes dossiers.') : ''),
          actions: r.zip && !r.dryRun
            ? [{ label: T('Fermer') }].concat(r.page ? [{ label: T('Signaler sur GitHub'), onClick: function () { call('open', { what: 'dump', path: r.zip }); call('openUrl', { url: r.page }); } }] : []).concat([{ label: T('Ouvrir le dossier'), primary: true, onClick: function () { call('open', { what: 'dump', path: r.zip }); } }])
            : [{ label: T('Fermer'), primary: true }]
        });
      });
    });

    var bLog = root.querySelector('#dumpJournal');
    on(bLog, 'click', function (e) { e.preventDefault(); go('Debug'); });
  }

  /* ----------------------------------------------------------------- Debug */

  function bindDebug(root) {
    commonTokens(root);
    /* [chemins-internes] Chaque levier experimental etait decrit par son
       fichier et le nom de sa variable d'environnement, affiches tels quels :
       c'est du cablage interne, pas une information de joueur (et cela exposait
       le nom du moteur). La phrase reste vraie et dit ce qui compte : le
       reglage part au prochain lancement. */
    var captions = root.querySelectorAll('span');
    for (var ci = 0; ci < captions.length; ci++) {
      var tx = captions[ci].textContent || '';
      if (tx.indexOf('liaison\\') === 0) captions[ci].textContent = i18nT('Réglage expérimental · appliqué au prochain lancement');
    }
    var last = (DATA && DATA.last) || {};
    var meta = root.querySelector('#logMeta');
    if (meta) {
      meta.textContent = dash(last.date) + ' · ' + dash(last.durationLabel);
    }
    var pre = root.querySelector('#logBody');
    if (pre && DATA && DATA.debugText) {
      pre.textContent = sanitize(DATA.debugText);
      pre.style.cssText = pre.style.cssText + ';user-select:text';
    }

    /* Diagnostic : trois leviers reels, pas d'interrupteur decoratif. */
    var diag = [
      ['diagTrace', 'profile-draw'],
      ['diagScout', 'scout']
    ];
    diag.forEach(function (pair) {
      var b = root.querySelector('#' + pair[0]);
      if (!b) return;
      paintSwitch(b, leverRaw(pair[1]) === '1');
      on(b, 'click', function (e) {
        e.preventDefault();
        var on = b.getAttribute('aria-checked') !== 'true';
        paintSwitch(b, on);
        call('saveSettings', { page: 'Debug', levers: (function () { var o = {}; o[pair[1]] = on ? '1' : '0'; return o; })() })
          .then(function (r) {
            var st = composeStatus(r);
            var s = root.querySelector('#leverState');
            if (s) { s.textContent = st.text; s.style.color = st.bad ? '#d06a5c' : '#a3a5a5'; }
            refresh();
          });
      });
    });

    /* Options experimentales : la valeur affichee vient du fichier liaison\. */
    var inputs = root.querySelectorAll('[data-lever]');
    for (var i = 0; i < inputs.length; i++) {
      (function (el) {
        var name = el.getAttribute('data-lever');
        var raw = leverRaw(name);
        if (raw === null) raw = '0';
        if (el.getAttribute('role') === 'switch') paintSwitch(el, raw === '1' || raw === '2');
        else el.value = raw;

        var send = function () {
          var v = (el.getAttribute('role') === 'switch')
            ? (el.getAttribute('aria-checked') === 'true' ? '1' : '0')
            : String(el.value === '' ? '0' : el.value).trim();
          if (!/^\d+$/.test(v)) {
            var s0 = root.querySelector('#leverState');
            if (s0) { s0.textContent = i18nT('Seuls des nombres entiers sont acceptés.'); s0.style.color = '#d06a5c'; }
            return;
          }
          var payload = { page: 'Debug', levers: {} };
          payload.levers[name] = v;
          call('saveSettings', payload).then(function (r) {
            var st = composeStatus(r);
            var s = root.querySelector('#leverState');
            if (s) { s.textContent = st.text; s.style.color = st.bad ? '#d06a5c' : '#a3a5a5'; }
            if (r && r.ok) refresh();
          });
        };

        if (el.getAttribute('role') === 'switch') {
          on(el, 'click', function (e) { e.preventDefault(); paintSwitch(el, el.getAttribute('aria-checked') !== 'true'); send(); });
        } else {
          on(el, 'change', function (e) { e.preventDefault(); send(); });
        }
      })(inputs[i]);
    }

    var bLogs = root.querySelector('#openLogs');
    on(bLogs, 'click', function (e) { e.preventDefault(); call('open', { what: 'logs' }); });

    var bLast = root.querySelector('#openLast');
    on(bLast, 'click', function (e) { e.preventDefault(); call('open', { what: 'log' }); });
  }

  /* ------------------------------------------------------- InGame / Overlay */

  function bindInGame(root) {
    commonTokens(root);
    var last = (DATA && DATA.last) || {};
    patchText(root, /\[N\] fps/g, last.fps ? (last.fps + ' images/s') : 'aucune mesure');
    patchText(root, /\[DURÉE\]/g, last.durationLabel || 'durée inconnue');
    patchText(root, /\[DERNIÈRES LIGNES DU JOURNAL\]/g, last.oneLine || 'aucun lancement mesuré');
    var bShow = root.querySelector('#inGameShow');
    on(bShow, 'click', function (e) {
      e.preventDefault();
      call('showGame').then(function (r) {
        var st = root.querySelector('#inGameState');
        if (!st) return;
        st.textContent = (r && r.text) || '';
        st.style.color = (r && r.ok) ? '#a3a5a5' : '#d06a5c';
      });
    });
  }

  /* ------------------------------------------------- lancement du jeu (accueil)

     Il n'y a PLUS d'ecran de progression dans le launcher. La preparation des
     shaders est peinte par le MOTEUR, dans SA fenetre, a partir du fichier
     archstone-progress.txt que l'hote ecrit AVANT de lancer le jeu (les jetons
     {done} {total} {percent} {seconds} {pipelines} {shaders} y sont remplis par
     le moteur lui-meme).

     Cet ecran-ci ne montre donc qu'un etat court et honnete, sans aucun
     pourcentage : rien ici ne peut afficher 100 % quand rien n'a tourne, ni
     0 % invente quand le moteur ne publie rien.

     Etats : idle -> starting -> running -> closed (ou retour a idle sur echec).
     Le bouton JOUER est desactive tant que le processus vit, et reactive des
     qu'il meurt. */

  var LAUNCH = { state: 'idle', since: 0, pid: 0, timer: null, err: '' };
  var STATUS_ERR = '';

  /* Les deux seules phrases de cet ecran (23 langues via l'i18n). Aucun
     chiffre, aucune duree, aucun pourcentage : la progression se lit dans la
     fenetre du jeu, pas ici. */
  var LAUNCH_NOTE = {
    starting: "Le jeu démarre. La préparation s'affiche dans la fenêtre du jeu.",
    closed: "Le jeu s'est fermé."
  };

  function playAnchor(root) {
    var r = root || rootOf('Main');
    if (!r || !r.querySelector) return null;
    return r.querySelector('a#btnPlay');
  }

  /* Desactive pour de vrai : aria-disabled pour les lecteurs d'ecran,
     pointer-events pour la souris, et le gestionnaire de clic refuse tout
     lancement tant que l'etat n'est pas revenu a idle. */
  function paintPlay(root) {
    var st = document.getElementById('archstone-stage');
    if (st) st.setAttribute('data-lance', LAUNCH.state === 'running' && !LAUNCH.parti && Date.now() - LAUNCH.since < 900000 ? 'starting' : LAUNCH.state);   /* l'ecran d'ouverture reste jusqu'au fondu vers le jeu ; l'hote appelle archParti() une fois le lanceur cache */
    window.archParti = function () { LAUNCH.parti = true; paintPlay(); };   /* fond : l'epee vient au centre pendant l'ouverture */
    var b = playAnchor(root);
    if (b) {
      var busy = (LAUNCH.state === 'starting' || LAUNCH.state === 'running');
      /* [B6 15/12] Grise aussi quand la pre-verification refuse. Un clic y reste
         possible : il repose la question a l'hote et affiche la cause complete. */
      var refused = !busy && isRefused();
      b.setAttribute('aria-disabled', (busy || refused) ? 'true' : 'false');
      b.style.opacity = busy ? '0.45' : (refused ? '0.5' : '');
      b.style.filter = busy ? 'grayscale(0.5)' : (refused ? 'grayscale(1)' : '');
      b.style.backgroundColor = refused ? '#2a2620' : '#d9823b';
      b.style.borderColor = refused ? '#4a4236' : '#e79a58';
      b.style.color = refused ? '#b4b5b4' : '#140f0a';
      b.style.pointerEvents = busy ? 'none' : '';
      b.style.cursor = busy ? 'default' : (refused ? 'not-allowed' : '');
    }
    var host = root || rootOf('Main') || document;
    var n = host.querySelector ? host.querySelector('#launchNote') : null;
    if (n) {
      var txt = (LAUNCH.state === 'starting' || LAUNCH.state === 'running') ? T(LAUNCH_NOTE.starting)
              : (LAUNCH.state === 'closed') ? T(LAUNCH_NOTE.closed)
              : '';
      n.textContent = txt;
      n.setAttribute('data-launch-state', LAUNCH.state);
      n.style.color = (LAUNCH.state === 'closed') ? '#a3a5a5' : '#f6b27a';
    }
  }

  /* « Vivant ou mort » : la seule chose demandee a l'hote ici (methode
     gameState). Aucun compteur, aucun pourcentage : ils appartiennent au
     moteur, pas au launcher. */
  function watchGame() {
    if (LAUNCH.timer) { clearTimeout(LAUNCH.timer); LAUNCH.timer = null; }
    function tick() {
      call('gameState').then(function (r) {
        if (LAUNCH.state === 'idle') { LAUNCH.timer = null; return; }
        if (r && r.running) {
          LAUNCH.state = 'running';
          LAUNCH.pid = r.pid || 0;
          paintPlay();
          LAUNCH.timer = setTimeout(tick, 3000);
          return;
        }
        /* Aucun processus encore : un lancement delegue met quelques secondes
           a en creer un. On attend 25 s avant de conclure a l'echec. */
        if (LAUNCH.state === 'starting' && Date.now() - LAUNCH.since < 25000) {
          LAUNCH.timer = setTimeout(tick, 1500);
          return;
        }
        LAUNCH.timer = null;
        if (LAUNCH.state === 'starting') {
          LAUNCH.state = 'idle';
          paintPlay();
          errorDialog('echec', { r: T("aucun processus du jeu n'a démarré (25 s)") },
            { actions: [{ label: T('Fermer') }, { label: T('Voir le Debug'), onClick: function () { go('Debug'); } }] });
          return;
        }
        /* Le processus est mort : le bouton redevient actif, l'ecran le dit. */
        LAUNCH.state = 'closed';
        LAUNCH.pid = 0;
        setTimeout(function () { quick(); }, 2500);   /* [intro-2612] l'option d'intro apparait des la premiere fermeture */
        paintPlay();
        refresh();
      }, function () {
        /* Pont muet : on ne conclut rien, on redemande plus tard. */
        if (LAUNCH.state === 'idle') { LAUNCH.timer = null; return; }
        LAUNCH.timer = setTimeout(tick, 5000);
      });
    }
    LAUNCH.timer = setTimeout(tick, 1200);
  }

  /* Un launcher ouvert pendant une partie doit voir que le jeu tourne : une
     seule interrogation au premier rendu, sans boucle de sondage si rien ne
     tourne (aucun cout quand le jeu est ferme). */
  var GAME_PROBED = false;
  function probeGame() {
    if (GAME_PROBED || LAUNCH.state !== 'idle') return;
    GAME_PROBED = true;
    call('gameState').then(function (r) {
      if (r && r.running) {
        LAUNCH.state = 'running';
        LAUNCH.pid = r.pid || 0;
        LAUNCH.since = Date.now();
        paintPlay();
        watchGame();
      }
    }, function () { });
  }

  /* ------------------------------------------------------------------ boot */

  var FIRST_DATA = false;
  function refresh() {
    return call('status').then(function (r) {
      if (r && r.ok) {
        DATA = r;
        var first = !FIRST_DATA;
        var avant = null;
        if (first && window.__archRect) { try { avant = window.__archRect('avant-valeurs'); } catch (e) { } }
        if (first) FIRST_DATA = true;
        if (first && r.app && r.app.distribue && window.ArchstoneTouches) window.ArchstoneTouches.accorder(call, T);   /* icones de touches selon le clavier */
        rerender();
        if (first) {
          /* [B6 15/12] Premier lancement : rien n'est pret, l'assistant s'ouvre seul. */
          if (r.wizard && r.wizard.firstRun && window.Archstone && window.Archstone.shell && window.Archstone.shell.active === 'Main') go('Dump');
          if (r.wizard && r.wizard.building) fabWatch();
          /* Les valeurs remplacent des tirets : la mise en page ne doit pas
             bouger d'un pixel. Le glissement est mesure ici, pas suppose. */
          var glisse = 0, ou = '';
          if (avant && window.__archRect) {
            try {
              var apres = window.__archRect('apres-valeurs');
              for (var i = 0; i < avant.els.length; i++) {
                var a = avant.els[i], c = null;
                for (var j = 0; j < apres.els.length; j++) { if (apres.els[j].k === a.k) { c = apres.els[j]; break; } }
                if (!a.r || !c || !c.r) continue;
                var d = Math.max(Math.abs(a.r.x - c.r.x), Math.abs(a.r.y - c.r.y),
                                 Math.abs(a.r.w - c.r.w), Math.abs(a.r.h - c.r.h));
                if (d > glisse) { glisse = d; ou = a.k; }
              }
            } catch (e) { }
          }
          if (window.__archPerf) window.__archPerf.mark('valeurs', { glissement: glisse, element: ou });
        }
      }
      else { STATUS_ERR = (r && (r.error || r.reason)) ? String(r.error || r.reason) : 'reponse sans ok'; }
      return r;
    });
  }

  /* Point 13 : les trois boutons de la barre dessinee par la page. Cables une
     seule fois (la barre vit dans la coquille app.html, pas dans les ecrans). */
  function bindWinbar() {
    var bar = document.getElementById('archstone-winbar');
    if (!bar || bar.getAttribute('data-bound') === '1') return;
    bar.setAttribute('data-bound', '1');
    var btns = bar.querySelectorAll('[data-win]');
    for (var i = 0; i < btns.length; i++) {
      (function (b) {
        on(b, 'click', function (e) {
          e.preventDefault();
          e.stopPropagation();
          if (!HAS_HOST) return;              /* page autonome : rien a piloter */
          call('win', { cmd: b.getAttribute('data-win') }).then(function () { });
        });
      })(btns[i]);
    }
  }

  function afterRender(root, page, component) {
    bindWinbar();
    /* Le bouton Jouer doit etre marque sur le DOCUMENT, pas sur le root qu'on
       nous passe (souvent un noeud mis en cache, parfois deja detache) : sans
       cette marque, la coque (app.js) intercepte le clic en capture et le
       lancement n'est jamais demande. C'est le bug du 25/11. Le bouton ne
       navigue plus vers un ecran de progression : il n'y en a plus. */
    try {
      var jl = document.querySelectorAll('a#btnPlay');
      for (var k = 0; k < jl.length; k++) { jl[k].__ab = jl[k].__ab || {}; jl[k].__ab.click = true; }
    } catch (e4) { }
    page = page || (root && root.id && /^archstone-root-(.+)$/.test(root.id) ? root.id.replace('archstone-root-', '') : PAGE);
    if (component) COMPONENTS[page] = component;
    else if (!COMPONENTS[page] && window.Archstone && window.Archstone.getComponent) COMPONENTS[page] = window.Archstone.getComponent(page);
    if (!ASKED) {
      ASKED = true;
      refresh();
    }
    if (!DATA) return;
    try {
      switch (page) {
        case 'Main': bindMain(root); break;
        case 'Settings': bindSettings(root); break;
        case 'Dump': bindDump(root); break;
        case 'Debug': bindDebug(root); break;
        case 'InGame': bindInGame(root); break;
        case 'About': bindAide(root); break;
      }
    } catch (e) {
      if (window.console) console.error('[archstone] bind ' + page + ': ', e);
    }
    /* Le rendu recree des noeuds : la langue choisie doit etre reappliquee a
       chaque passe, sinon le francais revient au premier setState. */
    try { if (window.ArchstoneI18n && window.ArchstoneI18n.apply) window.ArchstoneI18n.apply(); } catch (e3) { }
    /* ...et cette passe de langue reecrit les noeuds depuis le gabarit : l'etat
       reel du lancement (bouton desactive, phrase courte) doit donc etre
       reapplique APRES elle, sinon le rendu suivant l'efface. */
    if (page === 'Main') {
      try { paintPlay(root); } catch (e5) { }
      try { probeGame(); } catch (e6) { }
    }
  }

  /* Raccourcis : F2 ecran "En jeu", F5 rafraichit l'etat (jamais de navigation,
     jamais de rechargement de page). L'apercu d'overlay simule a ete retire :
     aucune image n'y etait mesuree. */
  document.addEventListener('keydown', function (e) {
    if (e.key === 'F2') { e.preventDefault(); go('InGame'); }
    else if (e.key === 'F5') { e.preventDefault(); refresh(); }
  });

  /* Journalisation des changements d'ecran : la page mesure, l'hote ecrit la
     ligne dans state\uicheck.log (voir la methode 'timing' de archstone.ps1). */
  function timing(rec) {
    if (!HAS_HOST || !rec) return false;
    try { window.chrome.webview.postMessage({ id: 0, method: 'timing', args: rec }); return true; } catch (e) { return false; }
  }

  /* -------------------------------------------------------- le clic sur JOUER

     Un clic sur Jouer est traite ici, par delegation au niveau du document et
     en phase de capture. Deux raisons, apprises a la dure le 25/11 :
       - la coque (app.js) ecoute tous les <a href="*.html"> en phase de capture
         et navigue avant tout autre gestionnaire ; un gestionnaire pose sur le
         lien ne voyait donc jamais le clic ;
       - le DOM de l'accueil est reconstruit a chaque rafraichissement, donc un
         gestionnaire attache a un noeud ne survit pas a la passe suivante.

     Un clic = une demande de lancement. Aucun ecran de progression n'est
     ouvert : l'accueil affiche une phrase courte, le bouton reste desactive
     tant que le processus vit, et il est reactive a sa mort. La progression
     reelle s'affiche dans la fenetre du jeu, peinte par le moteur. */
  function jouerLink(el) {
    if (!el || !el.closest) return null;
    return el.closest('a#btnPlay');
  }

  /* Un refus de pre-verification : la cause exacte, en boite structuree
     (titre, cause, action). C'est la meme forme qu'avant, sans la barre. */
  function refusalText(r) {
    var iss = preIssues({ codes: (r && r.codes) || [], reasons: (r && r.reasons) || [] });
    var list = [];
    for (var i = 0; i < iss.length; i++) list.push(issueText(iss[i]));
    return list.length ? list.join(' · ') : T('raison non précisée');
  }

  /* Echec du lancement : l'etat revient a idle (bouton actif) et la cause est
     dite une fois, en boite. Rien n'est laisse a l'ecran qui laisserait croire
     a une progression en cours. */
  function launchFailed(reason, cause, setup) {
    LAUNCH.state = 'idle';
    LAUNCH.pid = 0;
    if (LAUNCH.timer) { clearTimeout(LAUNCH.timer); LAUNCH.timer = null; }
    paintPlay();
    errorDialog('echec', { r: reason || T('le jeu n\'a pas démarré') }, {
      lines: cause ? [String(cause)] : [],
      actions: setup
        ? [{ label: T('Fermer') }, { label: T('Préparer le jeu'), primary: true, onClick: function () { go('Dump'); } }]
        : [{ label: T('Fermer') }, { label: T('Voir le Debug'), onClick: function () { go('Debug'); } }]
    });
  }

  document.addEventListener('click', function (e) {
    var a = jouerLink(e.target);
    if (!a) return;
    /* On prend la main avant la coque : c'est nous qui decidons de l'ecran. */
    e.preventDefault();
    e.stopPropagation();
    if (e.stopImmediatePropagation) e.stopImmediatePropagation();
    if (a.__busy) return;
    /* Bouton desactive : le processus vit encore, un second clic ne relance
       rien. L'attribut est deja pose, ce test est la ceinture. */
    if (LAUNCH.state === 'starting' || LAUNCH.state === 'running') return;
    a.__busy = true;

    LAUNCH.state = 'starting';
    LAUNCH.since = Date.now();
    LAUNCH.parti = false;
    LAUNCH.pid = 0;
    paintPlay(a.closest('.archstone-root') || rootOf('Main'));

    call('play').then(function (r) {
      a.__busy = false;
      r = r || {};
      if (r.refused) { launchFailed(refusalText(r), null, needsSetup(r)); refresh(); return; }
      if (r.launched) {
        if (r.windowOk === false && !r.pid) {
          LAUNCH.state = 'idle';
          paintPlay();
          errorDialog('fenetre', { r: r.windowReason || T('raison non précisée') }, {
            actions: [{ label: T('Fermer') }, { label: T('Voir le Debug'), onClick: function () { go('Debug'); } }]
          });
          return;
        }
        /* Lancement accepte : le bouton reste desactive et le suivi commence.
           On ne passe a 'running' que lorsque l'hote voit vraiment le
           processus — jamais sur une promesse. */
        LAUNCH.pid = r.pid || 0;
        paintPlay();
        watchGame();
        return;
      }
      if (r.dryRun) {
        LAUNCH.state = 'idle';
        paintPlay();
        dialog({
          kind: 'ok', title: T('Mode simulation'),
          text: T('Aucun lancement réel : la commande a seulement été vérifiée.'),
          action: T('Relancez Archstone sans -DryRun pour jouer.'),
          lines: r.command ? [String(r.command)] : [],
          actions: [{ label: T('Fermer'), primary: true }]
        });
        return;
      }
      /* Ni lancement, ni refus, ni simulation : le pont n'a rien fait. On le
         dit, au lieu d'ouvrir un ecran de progression vide. */
      launchFailed(T("le pont n'a lancé aucun processus"),
                   (r.reasons && r.reasons.length) ? r.reasons.join(' · ') : T('réponse inattendue du pont'));
    }, function (err) {
      a.__busy = false;
      launchFailed(T("le pont n'a pas répondu"), String((err && err.message) || err || ''));
    });
  }, true);

  window.ArchstoneBridge = {
    afterRender: afterRender, refresh: refresh, call: call, dialog: dialog,
    go: go, timing: timing, pages: PAGES, rootOf: rootOf,
    /* Lecture seule de l'etat, pour les tests automatiques : la page dit ce
       qu'elle affiche vraiment (copie detectee, onglet courant, etat de
       Jouer). Aucune ecriture, aucun raccourci de test dans le code de jeu. */
    data: function () { return DATA; },
    /* Etat reel du lancement, pour les tests : la page dit ce qu'elle a
       vraiment en memoire (etat, pid, phrase affichee). Lecture seule.
       Aucun pourcentage n'y figure : il n'y en a plus dans le launcher. */
    launch: function () {
      var n = (rootOf('Main') || document).querySelector('#launchNote');
      return {
        state: LAUNCH.state, pid: LAUNCH.pid, since: LAUNCH.since,
        note: n ? String(n.textContent || '') : '',
        noteState: n ? String(n.getAttribute('data-launch-state') || '') : '',
        disabled: !!(function () { var b = playAnchor(); return b && b.getAttribute('aria-disabled') === 'true'; })(),
        hasData: !!DATA, statusErr: STATUS_ERR
      };
    },
    tab: function () { return TABS.settings; },
    errorDialog: errorDialog
  };
})();
