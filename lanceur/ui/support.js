/* ============================================================================
   Archstone v2.1 - ui/support.js

   Runtime de rendu des ecrans de la maquette (D:\...\liaison\archstone-maquette).
   Le support.js d'origine n'est pas livre avec la maquette : ce fichier le
   remplace et implemente exactement ce que les .html utilisent :

     - <helmet> ... </helmet>            deplace dans <head> (styles, polices)
     - {{ expression }}                  interpolation texte + attributs
     - <sc-for list="..." as="t">        repetition (portee par element)
     - <sc-if value="...">               affichage conditionnel
     - onClick / onInput / onChange      valeur = fonction issue de renderVals()
     - class Component extends DCLogic   this.props / this.state / this.setState
     - href="X.dc.html"                  reecrit vers X.html (nom reel du fichier)

   v2.1 : le moteur n'est plus un singleton. Chaque ecran devient une "vue"
   (View) independante : son propre gabarit, son propre composant, son propre
   point de montage. Les sept pages autonomes se comportent exactement comme
   avant (une seule vue, la page du document) ; app.html en monte sept dans le
   meme document et ne change plus jamais de page (voir app.js).

   Aucune dependance, aucun acces reseau. Les .html de la maquette ne sont pas
   modifies : ils sont servis tels quels (copie octet pour octet dans ui/).
   ========================================================================= */
(function () {
  'use strict';

  var PAGE = (function () {
    var n = (location.pathname || '').split('/').pop() || '';
    return n.replace(/\.html?$/i, '') || 'Main';
  })();

  var EXPR_CACHE = Object.create(null);

  /* ---------------------------------------------------------------- 1. eval */

  function compile(expr) {
    if (EXPR_CACHE[expr]) return EXPR_CACHE[expr];
    var fn;
    try {
      /* 'with' : les variables de la portee (t, item, state...) se resolvent
         par la chaine de prototypes des objets de portee. */
      fn = new Function('$s', 'with ($s) { return (' + expr + '); }');
    } catch (e) {
      if (window.console) console.error('[archstone] expression invalide: ' + expr, e);
      fn = function () { return undefined; };
    }
    EXPR_CACHE[expr] = fn;
    return fn;
  }

  function evalExpr(src, scope) {
    if (src == null) return undefined;
    var m = /^\s*\{\{([\s\S]*)\}\}\s*$/.exec(src);
    var code = m ? m[1] : src;
    try { return compile(code)(scope); } catch (e) { return undefined; }
  }

  var MUSTACHE = /\{\{([\s\S]*?)\}\}/g;

  function interpString(str, scope) {
    if (typeof str !== 'string' || str.indexOf('{{') < 0) return str;
    return str.replace(MUSTACHE, function (_, code) {
      var v = evalExpr(code, scope);
      return (v === null || v === undefined) ? '' : String(v);
    });
  }

  /* ------------------------------------------------------------- 2. events */

  function ensureBound(el) {
    el.__archBound = el.__archBound || {};
    for (var ev in el.__arch) {
      if (el.__archBound[ev]) continue;
      (function (evt) {
        el.addEventListener(evt, function (e) {
          if (el.__arch && typeof el.__arch[evt] === 'function') el.__arch[evt].call(el, e);
        });
      })(ev);
      el.__archBound[ev] = true;
    }
  }

  function bindHandler(el, attrName, fn) {
    var evt = attrName.replace(/^on/i, '').toLowerCase();
    el.__arch = el.__arch || {};
    el.__arch[evt] = fn;
    ensureBound(el);
  }

  /* ---------------------------------------------------------- 3. template */

  function cloneDeep(n) {
    var c = n.cloneNode(false);
    if (n.__arch) { c.__arch = n.__arch; ensureBound(c); }
    for (var i = 0; i < n.childNodes.length; i++) c.appendChild(cloneDeep(n.childNodes[i]));
    return c;
  }

  function interpAttrs(el, scope) {
    var attrs = [];
    for (var i = 0; i < el.attributes.length; i++) attrs.push(el.attributes[i]);
    for (var j = 0; j < attrs.length; j++) {
      var a = attrs[j];
      var name = a.name;
      var v = a.value;
      if (name.indexOf('hint-placeholder') === 0) { el.removeAttribute(name); continue; }
      if (v.indexOf('{{') < 0) continue;
      var whole = /^\s*\{\{([\s\S]*)\}\}\s*$/.exec(v);
      if (whole) {
        var val = evalExpr(v, scope);
        if (typeof val === 'function') { bindHandler(el, name, val); el.removeAttribute(name); continue; }
        if (val === null || val === undefined) { el.removeAttribute(name); continue; }
        el.setAttribute(name, String(val));
      } else {
        el.setAttribute(name, interpString(v, scope));
      }
    }
  }

  function interpolateTree(node, scope) {
    var kids = node.childNodes;
    for (var i = 0; i < kids.length; i++) {
      var c = kids[i];
      if (c.nodeType === 3) {
        if (c.nodeValue && c.nodeValue.indexOf('{{') >= 0) c.nodeValue = interpString(c.nodeValue, scope);
      } else if (c.nodeType === 1) {
        interpAttrs(c, scope);
        interpolateTree(c, scope);
      }
    }
  }

  /* Developpe sc-for / sc-if dans 'parent', puis interpole avec 'scope'. */
  function expand(parent, scope) {
    var kids = [];
    for (var i = 0; i < parent.children.length; i++) kids.push(parent.children[i]);
    for (var k = 0; k < kids.length; k++) {
      var el = kids[k];
      var tag = el.tagName;
      if (tag === 'SC-FOR') {
        var list = evalExpr(el.getAttribute('list'), scope);
        var as = el.getAttribute('as') || 'item';
        var tpl = el.innerHTML;
        var frag = document.createDocumentFragment();
        var arr = (list && typeof list.length === 'number') ? Array.prototype.slice.call(list) : [];
        for (var j = 0; j < arr.length; j++) {
          var sc = Object.create(scope);
          sc[as] = arr[j];
          sc[as + 'Index'] = j;
          sc['$index'] = j;
          var built = buildInto(document.createElement('div'), tpl, sc);
          while (built.firstChild) frag.appendChild(built.firstChild);
        }
        parent.replaceChild(frag, el);
      } else if (tag === 'SC-IF') {
        if (evalExpr(el.getAttribute('value'), scope)) {
          var f2 = document.createDocumentFragment();
          var b2 = buildInto(document.createElement('div'), el.innerHTML, scope);
          while (b2.firstChild) f2.appendChild(b2.firstChild);
          parent.replaceChild(f2, el);
        } else {
          parent.removeChild(el);
        }
      } else {
        expand(el, scope);
      }
    }
    interpolateTree(parent, scope);
  }

  function buildInto(holder, html, scope) {
    holder.innerHTML = html;
    expand(holder, scope);
    return holder;
  }

  /* -------------------------------------------------------------- 4. morph */

  function syncAttrs(cur, next) {
    var i, a, keep = {};
    for (i = 0; i < next.attributes.length; i++) {
      a = next.attributes[i];
      keep[a.name] = true;
      if (cur.getAttribute(a.name) !== a.value) cur.setAttribute(a.name, a.value);
    }
    var drop = [];
    for (i = 0; i < cur.attributes.length; i++) {
      a = cur.attributes[i];
      if (!keep[a.name]) drop.push(a.name);
    }
    for (i = 0; i < drop.length; i++) cur.removeAttribute(drop[i]);
  }

  function morphNode(cur, next) {
    if (!cur || !next) return;
    if (cur.nodeType !== next.nodeType) { cur.parentNode.replaceChild(cloneDeep(next), cur); return; }
    if (cur.nodeType === 3) { if (cur.nodeValue !== next.nodeValue) cur.nodeValue = next.nodeValue; return; }
    if (cur.nodeType !== 1) return;
    if (cur.tagName !== next.tagName) { cur.parentNode.replaceChild(cloneDeep(next), cur); return; }
    syncAttrs(cur, next);
    if (next.__arch) { cur.__arch = next.__arch; ensureBound(cur); }
    var i;
    var cc = cur.childNodes, sc = next.childNodes;
    var min = Math.min(cc.length, sc.length);
    for (i = 0; i < min; i++) morphNode(cc[i], sc[i]);
    for (i = cc.length - 1; i >= min; i--) cur.removeChild(cc[i]);
    for (i = min; i < sc.length; i++) cur.appendChild(cloneDeep(sc[i]));
  }

  /* ------------------------------------------------------------ 5. DCLogic */

  function DCLogic(props) {
    this.props = props || {};
    this.state = {};
  }
  DCLogic.prototype.setState = function (patch) {
    var owner = this.__view;
    if (typeof patch === 'function') patch = patch(this.state);
    if (patch) for (var k in patch) if (Object.prototype.hasOwnProperty.call(patch, k)) this.state[k] = patch[k];
    if (owner) owner.schedule(); else scheduleRender();
  };
  DCLogic.prototype.forceUpdate = function () {
    var owner = this.__view;
    if (owner) owner.schedule(); else scheduleRender();
  };

  /* ----------------------------------------------------------------- 5b. vue
     Une vue = un ecran : gabarit, composant, point de montage, props locales.
     Le moteur ne partage plus aucun etat mutable d'un ecran a l'autre. */

  function View(page, tplHtml, component, rootEl) {
    this.page = page;
    this.tpl = tplHtml;
    this.component = component;
    this.rootEl = rootEl;
    this.extraProps = {};
    this.pending = false;
    this.inRender = false;
    this.renders = 0;
    this.lastRenderMs = 0;
    if (component) { component.__view = this; component.__baseProps = component.__baseProps || {}; }
  }

  View.prototype.currentProps = function () {
    var p = {};
    var src = (this.component && this.component.__baseProps) || {};
    for (var k in src) if (Object.prototype.hasOwnProperty.call(src, k)) p[k] = src[k];
    for (var k2 in this.extraProps) if (Object.prototype.hasOwnProperty.call(this.extraProps, k2)) p[k2] = this.extraProps[k2];
    return p;
  };

  View.prototype.renderNow = function () { renderPass(this); };

  View.prototype.schedule = function () {
    /* Rendu synchrone : un setState doit etre visible immediatement (et ne
       depend pas de requestAnimationFrame, qui ne se declenche pas quand la
       fenetre est masquee). La garde empeche toute re-entrance. */
    if (this.inRender || this.pending) return;
    this.renderNow();
  };

  function renderPass(view) {
    var component = view.component;
    if (!component || !view.rootEl) return;
    if (view.inRender) return;
    view.inRender = true;
    var t0 = (window.performance ? performance.now() : Date.now());
    try {
      component.props = view.currentProps();
      var vals;
      try {
        vals = component.renderVals() || {};
      } catch (e) {
        if (window.console) console.error('[archstone] renderVals a leve: ', e);
        vals = {};
        var err = document.createElement('pre');
        err.style.cssText = 'color:#d06a5c;padding:24px;font:13px monospace;white-space:pre-wrap';
        err.textContent = 'Erreur de rendu sur ' + view.page + ' :\n' + (e && e.stack ? e.stack : e);
        view.rootEl.innerHTML = '';
        view.rootEl.appendChild(err);
        return;
      }
      var scope = Object.create(null);
      scope.$props = component.props;
      scope.$state = component.state;
      scope.$html = function (h) { return h; };
      for (var k in vals) scope[k] = vals[k];
      for (var sk in component.state) if (!(sk in scope)) scope[sk] = component.state[sk];
      var holder = document.createElement('div');
      holder.id = view.rootEl.id || 'archstone-root';
      holder.className = view.rootEl.className || '';
      holder.style.cssText = 'width:100%;height:100%;overflow:hidden';
      buildInto(holder, view.tpl, scope);
      morphNode(view.rootEl, holder);
      view.renders++;
      view.lastRenderMs = (window.performance ? performance.now() : Date.now()) - t0;
      if (window.ArchstoneBridge && window.ArchstoneBridge.afterRender) {
        try { window.ArchstoneBridge.afterRender(view.rootEl, view.page, component); } catch (e2) {
          if (window.console) console.error('[archstone] bridge.afterRender: ', e2);
        }
      }
    } finally {
      view.inRender = false;
    }
  }

  /* -------------------------------------------------------------- 6. boot */

  function propsFromQuery(base) {
    var p = {};
    for (var k in base) if (Object.prototype.hasOwnProperty.call(base, k)) p[k] = base[k];
    var q = location.search.replace(/^\?/, '');
    if (!q) return p;
    q.split('&').forEach(function (kv) {
      if (!kv) return;
      var i = kv.indexOf('=');
      var key = decodeURIComponent(i < 0 ? kv : kv.slice(0, i));
      var val = i < 0 ? '' : decodeURIComponent(kv.slice(i + 1).replace(/\+/g, ' '));
      if (val !== '' && isFinite(Number(val))) p[key] = Number(val);
      else p[key] = val;
    });
    return p;
  }

  function makeComponent(sourceText, baseProps) {
    if (!sourceText) {
      var plain = new DCLogic(baseProps);
      plain.renderVals = function () { return {}; };
      return plain;
    }
    try {
      var Klass = new Function('DCLogic', sourceText + '\n;return Component;')(DCLogic);
      return new Klass(baseProps);
    } catch (e) {
      if (window.console) console.error('[archstone] composant illisible: ', e);
      var fallback = new DCLogic(baseProps);
      fallback.renderVals = function () { return {}; };
      return fallback;
    }
  }

  var VIEWS = [];

  function createView(opts) {
    opts = opts || {};
    var page = opts.page || PAGE;
    var baseProps = propsFromQuery(opts.props || {});
    var component = makeComponent(opts.script || '', baseProps);
    component.__baseProps = baseProps;
    var view = new View(page, opts.html || '', component, opts.root || null);
    VIEWS.push(view);
    return view;
  }

  function bootStandalone() {
    /* 6a. <helmet> -> <head> */
    var dc = document.querySelector('x-dc');
    if (!dc) return false;
    var helmet = dc.querySelector('helmet');
    if (helmet) {
      var hf = document.createDocumentFragment();
      while (helmet.firstChild) hf.appendChild(helmet.firstChild);
      (document.head || document.documentElement).appendChild(hf);
      if (helmet.parentNode) helmet.parentNode.removeChild(helmet);
    }

    var scriptEl = document.querySelector('script[type="text/x-dc"][data-dc-script]');
    var base = {};
    if (scriptEl) {
      try { base = JSON.parse(scriptEl.getAttribute('data-props') || '{}'); } catch (e) { base = {}; }
    }

    /* 6b. point demontage (remplace <x-dc>) */
    var rootEl = document.createElement('div');
    rootEl.id = 'archstone-root';
    rootEl.style.cssText = 'width:100%;height:100%;overflow:hidden';
    dc.parentNode.replaceChild(rootEl, dc);

    /* 6c. la vue de cette page */
    var view = createView({
      page: PAGE,
      html: dc.innerHTML,
      script: scriptEl ? (scriptEl.textContent || '') : '',
      props: base,
      root: rootEl
    });
    view.renderNow();

    /* 6d. navigation : la maquette pointe vers X.dc.html, les fichiers sont X.html */
    document.addEventListener('click', function (e) {
      var a = e.target && e.target.closest ? e.target.closest('a[href]') : null;
      if (!a) return;
      var href = a.getAttribute('href') || '';
      if (!/\.dc\.html(\?|#|$)/.test(href)) return;
      e.preventDefault();
      if (window.Archstone && window.Archstone.show) { window.Archstone.show(href.replace(/\.dc\.html.*$/, '')); return; }
      location.href = href.replace(/\.dc\.html/, '.html');
    }, true);
    return true;
  }

  /* Le pont (bridge.js) est charge apres coup : les pages de la maquette ne
     connaissent que support.js et ne doivent pas etre modifiees. */
  function loadBridge() {
    if (document.querySelector('script[data-archstone-bridge]')) return;
    var s = document.createElement('script');
    s.src = 'bridge.js';
    s.setAttribute('data-archstone-bridge', '1');
    s.onload = function () {
      if (!window.ArchstoneBridge) return;
      for (var i = 0; i < VIEWS.length; i++) {
        try { window.ArchstoneBridge.afterRender(VIEWS[i].rootEl, VIEWS[i].page, VIEWS[i].component); } catch (e) { }
      }
    };
    (document.head || document.documentElement).appendChild(s);
  }

  /* ---------------------------------------------------------------- 7. API */

  function primaryView() {
    if (window.Archstone && window.Archstone.shell && window.Archstone.shell.active) {
      var pv = viewFor(window.Archstone.shell.active);
      if (pv) return pv;
    }
    return VIEWS[0] || null;
  }

  function viewFor(page) {
    for (var i = 0; i < VIEWS.length; i++) if (VIEWS[i].page === page) return VIEWS[i];
    return null;
  }

  var scheduleRender = function () {
    for (var i = 0; i < VIEWS.length; i++) VIEWS[i].schedule();
  };

  window.Archstone = {
    page: PAGE,
    views: VIEWS,
    createView: createView,
    viewFor: viewFor,
    rerender: scheduleRender,
    setProps: function (obj, page) {
      if (page) {
        var v = viewFor(page);
        if (v) { for (var k in obj) if (Object.prototype.hasOwnProperty.call(obj, k)) v.extraProps[k] = obj[k]; v.schedule(); }
        return;
      }
      for (var i = 0; i < VIEWS.length; i++) {
        for (var k2 in obj) if (Object.prototype.hasOwnProperty.call(obj, k2)) VIEWS[i].extraProps[k2] = obj[k2];
        VIEWS[i].schedule();
      }
    },
    getState: function () { var v = primaryView(); return v ? v.component.state : null; },
    getProps: function () { var v = primaryView(); return v ? v.currentProps() : null; },
    getComponent: function (page) { var v = page ? viewFor(page) : primaryView(); return v ? v.component : null; },
    DCLogic: DCLogic
  };

  function start() {
    /* Mode page autonome (les sept fichiers de la maquette) ; en mode app.html
       il n'y a pas de <x-dc> dans le document : app.js monte les sept vues. */
    if (!bootStandalone()) {
      if (window.console) console.log('[archstone] support.js : document sans <x-dc>, montage par la coquille');
    }
    loadBridge();
  }

  if (document.readyState === 'loading') {
    document.addEventListener('DOMContentLoaded', start);
  } else {
    start();
  }
})();
