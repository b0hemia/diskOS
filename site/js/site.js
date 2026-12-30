/* diskOS v6 / v1 - the scroll show.
   One sticky theatre holds three layers (the pressed disc, the eight worlds, the lit stage).
   Scroll position drives which layer is on and how it hands over to the next; nothing
   moves on its own. */
(function () {
  'use strict';
  var root = document.documentElement;
  if (!root.classList.contains('js')) root.classList.add('js');
  var reduceMQ = window.matchMedia('(prefers-reduced-motion: reduce)');
  var fineMQ = window.matchMedia('(pointer: fine)');
  root.classList.toggle('full', !reduceMQ.matches);
  root.classList.toggle('calm', reduceMQ.matches);
  root.classList.toggle('intro', !reduceMQ.matches);

  function start() {

  var THEMES = [
    { key: 'default', name: 'halo', song: 'Between Tides', artist: 'Iona Relay', rgb: '255,55,95' },
    { key: 'something', name: 'something', song: 'Open Circuit', artist: 'Decimal Choir', rgb: '255,74,58' },
    { key: 'hi-fi', name: 'hi-fi', song: 'Amber Window', artist: 'Caldera Lines', rgb: '255,166,48' },
    { key: 'terminal', name: 'terminal', song: 'Return Signal', artist: 'Port Meridian', rgb: '61,255,122' },
    { key: 'bauhaus', name: 'bauhaus', song: 'Red Interval', artist: 'Ada Assembly', rgb: '224,64,44' },
    { key: 'blueprint', name: 'blueprint', song: 'Section Three', artist: 'Datum Season', rgb: '110,170,255' },
    { key: 'stone', name: 'stone', song: 'Slow Strata', artist: 'Cairn Loom', rgb: '127,224,176' },
    { key: 'zine', name: 'zine', song: 'Leave A Mark', artist: 'Cut Paper Union', rgb: '255,61,165' }
  ];
  var ROSE = '255,55,95';

  function clamp(v, a, b) { return v < a ? a : v > b ? b : v; }
  function c01(v) { return clamp(v, 0, 1); }
  function lerp(a, b, t) { return a + (b - a) * t; }
  function sstep(a, b, v) { var t = c01((v - a) / (b - a)); return t * t * (3 - 2 * t); }
  function inOut(t) { return t < .5 ? 4 * t * t * t : 1 - Math.pow(-2 * t + 2, 3) / 2; }
  function outCubic(t) { return 1 - Math.pow(1 - t, 3); }
  function $(s, r) { return (r || document).querySelector(s); }
  function $$(s, r) { return Array.prototype.slice.call((r || document).querySelectorAll(s)); }

  /* Resolve the initial fragment only after the final layout and fonts are ready. */
  function restoreInitialHash() {
    var hash = location.hash, id;
    if (!hash || hash === '#main') return;
    try { id = decodeURIComponent(hash.slice(1)); } catch (e) { return; }
    var names = THEMES.map(function (t) { return t.name; });
    if (['top', 'tracklist', 'themes', 'install'].indexOf(id) < 0 && names.indexOf(id) < 0) return;
    var target = document.getElementById(id);
    if (!target) return;
    var cancelled = false;
    var inputs = ['wheel', 'touchstart', 'pointerdown', 'keydown', 'click', 'hashchange'];
    function cleanup() {
      inputs.forEach(function (type) { window.removeEventListener(type, cancel, true); });
      window.removeEventListener('load', ready);
    }
    function cancel() { cancelled = true; cleanup(); }
    function land() {
      cleanup();
      if (cancelled || location.hash !== hash) return;
      if (M) { measure(); kick(); }
      if (root.classList.contains('full')) {
        if (jump('#' + id)) return;
        var k = names.indexOf(id);
        if (k >= 0) {
          window.scrollTo({ top: Math.round(themeTop(k)), behavior: 'smooth' });
          return;
        }
      }
      target.scrollIntoView({ block: 'start', behavior: 'auto' });
    }
    function ready() {
      requestAnimationFrame(function () {
        if (cancelled) return;
        if (document.fonts && document.fonts.ready) {
          document.fonts.ready.then(function () { requestAnimationFrame(land); });
        } else requestAnimationFrame(land);
      });
    }
    inputs.forEach(function (type) { window.addEventListener(type, cancel, { capture: true, passive: true }); });
    if (document.readyState === 'complete') ready();
    else window.addEventListener('load', ready, { once: true });
  }


  if (!root.classList.contains('full')) {
    reduceMQ.addEventListener && reduceMQ.addEventListener('change', function () { location.reload(); });
    restoreInitialHash();
    return;
  }

  /* ==================================================================
     THE SHOW
     ================================================================== */
  var theatre = $('.theatre');
  var press = $('.press', theatre), worldsL = $('.worlds', theatre), stage = $('.stage', theatre);
  var discCss = $('.disc-css', press), scene = $('.scene', press), sceneCv = $('canvas', scene), sceneCx = sceneCv.getContext('2d');
  var hub = $('.hub', press), hubA = $('.hub-a', hub), hubB = $('.hub-b', hub);
  var stCase = $('.st-case');
  var hand = $('.hand', theatre);
  var worlds = $$('.world', worldsL);
  var heroCopy = $('.hero-copy'), heroSec = $('.act-hero'), tracksSec = $('.act-tracks');
  var tlHead = $('.tl-head');
  var items = $$('.tracks li');
  var thBridge = $('.th-bridge'), thRun = $('.th-run'), thIntro = $('.th-intro');
  var clBridge = $('.cl-bridge'), show = $('.show');
  var indexNav = $('.index'), indexBtns = $$('.index button');
  var stScreenLive = $('.st-live .st-screen', stage), stScreenMir = $('.st-mirror .st-screen', stage);
  var stNow = $('.st-now', stage);
  var NT = THEMES.length;
  var OPEN = .397, SHARE = .2821; /* screen / record, screen / picture (measured in the rendered scene) */
  var HOLD = .6; /* segments of scroll that halo is held whole before the first sweep (css .th-run adds the same) */

  /* ---------------- state ---------------- */
  var W = 0, H = 0, phone = false, G = null, M = null;
  var pageVisible = !document.hidden;
  var layoutStill = false, theatreVisible = true;
  var raf = 0, lastT = 0, introT0 = 0;
  var ys = window.scrollY; /* the softly following scroll position */
  var ang = -2.2, pointerAng = null, pointerAt = -1e9;
  var curK = -2, hubK = -1, hubSrc = 'np-city-of-stars', hubBusy = 0;
  var shown = -1, stageReady = false;
  var lastScrollY = -1, scrollDirty = true;
  var lastOn = { press: null, worlds: null, stage: null };
  var worldCur = -1, worldShown = -1, roomRGB = ROSE;

  function setRoom(rgb) {
    if (rgb === roomRGB) return;
    roomRGB = rgb; root.style.setProperty('--room', rgb);
  }

  /* ---------------- geometry for every act ---------------- */
  function computeGeo() {
    var g = {};
    if (!phone) {
      /* the rendered scene and the drawn record share centre, size and opening: 4.572 cm of screen on 12 cm of record */
      g.hero = { cx: .715 * W, cy: .52 * H, R: Math.min(.36 * W, .60 * H), hub: OPEN };
      g.deck = { cx: .715 * W, cy: .5 * H, R: Math.min(.36 * W, .60 * H, 640) * 1.1, hub: .45 };
      var sd = Math.min(.74 * H, .48 * W, 760);
      g.sweep = { cx: .63 * W, cy: .52 * H, d: sd };
      var ad = Math.min(.36 * H, .25 * W, 440);
      var cw = Math.min(W, 1440), cl = (W - cw) / 2;
      g.stage = { cx: .715 * W, cy: .5 * H, d: Math.min(.36 * W, .60 * H, 640) * 2 * OPEN, rx: .98, ry: .62, c: .3 };
    } else {
      var R = Math.min(.64 * W, .34 * H, 300);
      g.hero = { cx: .5 * W, cy: 76 + .80 * R, R: R, hub: OPEN };
      var Rd = Math.min(.64 * W, .33 * H, 300); /* as wide as the gutters allow, so the screen at the hub reads */
      g.deck = { cx: .5 * W, cy: 64 + Rd * .86, R: Rd, hub: .62 };
      var sdp = Math.min(.84 * W, .46 * H);
      g.sweep = { cx: .5 * W, cy: 84 + sdp / 2, d: sdp };
      var adp = Math.min(.44 * W, .21 * H);
      g.stage = { cx: .5 * W, cy: 60 + .92 * adp, d: adp, rx: .74, ry: .62, c: .32 };
    }
    g.stage.floorY = g.stage.cy + g.stage.d * (phone ? .9 : .84);
    return g;
  }

  function docTop(el) { return el.getBoundingClientRect().top + window.scrollY; }

  function measure() {
    root.classList.add('full');
    W = theatre.clientWidth; H = theatre.clientHeight; phone = W <= 860;
    G = computeGeo();
    var s = G.sweep, a = G.stage;
    theatre.style.setProperty('--sx', s.cx.toFixed(1) + 'px');
    theatre.style.setProperty('--sy', s.cy.toFixed(1) + 'px');
    theatre.style.setProperty('--sd', s.d.toFixed(1) + 'px');
    root.style.setProperty('--sx', s.cx.toFixed(1) + 'px');
    root.style.setProperty('--sy', s.cy.toFixed(1) + 'px');
    root.style.setProperty('--sd', s.d.toFixed(1) + 'px');
    stage.style.setProperty('--ax', a.cx.toFixed(1) + 'px');
    stage.style.setProperty('--ay', a.cy.toFixed(1) + 'px');
    stage.style.setProperty('--ad', a.d.toFixed(1) + 'px');
    stage.style.setProperty('--floorY', a.floorY.toFixed(1) + 'px');
    /* where the text sits so it never covers the screen */
    var h = G.hero, dk = G.deck;
    root.style.setProperty('--heroTop', Math.round(h.cy + h.R * .74) + 'px');
    root.style.setProperty('--pBot', Math.round(dk.cy + dk.R * .74) + 'px');
    G.capTop = Math.round(dk.cy + dk.R * .74 + 30);
    root.style.setProperty('--capTop', G.capTop + 'px');
    root.style.setProperty('--introTop', Math.round(phone ? s.cy + s.d / 2 + 54 : .15 * H) + 'px');


    var y0 = window.scrollY;
    M = {};
    M.heroLen = Math.max(1, heroSec.offsetHeight - (phone ? .55 : .4) * H);
    M.items = items.map(function (li) { var t = li.getBoundingClientRect().top + y0; return [t, t + li.offsetHeight, $('.tr', li).offsetHeight]; });
    var bt = docTop(thBridge);
    M.bridgeStart = bt - H;
    M.bridgeEnd = bt + thBridge.offsetHeight - H;
    /* Hand over before the theme layer and bridge glow begin at t2 = .2. */
    M.trackEnd = M.bridgeStart + .2 * (M.bridgeEnd - M.bridgeStart);
    M.sweepLen = Math.max(1, thRun.offsetHeight);
    M.sweepEnd = M.bridgeEnd + M.sweepLen;
    M.b34Len = Math.max(1, clBridge.offsetHeight);
    M.showEnd = docTop(show) + show.offsetHeight;
    M.docMax = Math.max(1, document.documentElement.scrollHeight - window.innerHeight);
    /* The hero can scroll; only the pinned captions and controls must fit. */
    var captionH = Math.max.apply(Math, M.items.map(function (m) { return m[2]; }));
    var infoH = Math.max.apply(Math, worlds.map(function (w) { return $('.info', w).offsetHeight; }));
    var headerH = $('.bar').offsetHeight;
    layoutStill = phone ? G.capTop + captionH + 32 > H ||
      s.cy + s.d / 2 + 6 + indexNav.offsetHeight + infoH + 22 > H ||
      indexNav.offsetWidth + 32 > W :
      H < 560 || captionH + headerH + 32 > H ||
      infoH + clamp(.07 * H, 28, 72) + headerH + 16 > H ||
      indexNav.offsetHeight + 2 * (headerH + 16) > H;
    root.classList.toggle('full', !layoutStill);
    root.classList.toggle('calm', layoutStill);
    if (layoutStill) root.classList.remove('intro');
    document.dispatchEvent(new Event('diskos-layout'));
    scrollDirty = true;
  }

  /* ---------------- hub: each new screen opens from the centre out ---------------- */
  function setHub(name, immediate) {
    var src = 'img/' + name + '.webp';
    if (immediate) {
      if (name === hubSrc && hubA.getAttribute('src') === src &&
          hubB.getAttribute('src') === src && !hubB.classList.contains('in')) return;
      ++hubBusy; /* Cancel pending decodes and reveal timers before the bridge. */
      hubSrc = name;
      hubA.src = src; hubB.src = src;
      hubB.classList.remove('in');
      return;
    }
    if (name === hubSrc) return;
    hubSrc = name;
    var my = ++hubBusy;
    var pre = new Image(); pre.src = src;
    var go = function () {
      if (my !== hubBusy) return;
      hubB.classList.remove('in');
      hubB.src = src;
      void hubB.offsetWidth;
      hubB.classList.add('in');
      setTimeout(function () { if (my === hubBusy) { hubA.src = src; hubB.classList.remove('in'); } }, 950);
    };
    (pre.decode ? pre.decode() : Promise.resolve()).then(go, go);
  }

  /* ---------------- act 4: which theme is on the screen ---------------- */
  var swapState = false, showToken = 0;
  function showTheme(i) {
    if (i === shown) return;
    shown = i;
    var t = THEMES[i];
    var src = 'img/np-' + t.key + '-dark.webp';
    var my = ++showToken;
    var pre = new Image(); pre.src = src;
    var go = function () {
      if (my !== showToken) return;
      var set = $$(swapState ? '.g-a' : '.g-b', stage);
      set.forEach(function (im) { im.src = src; });
      swapState = !swapState;
      stage.classList.toggle('swap', swapState);
      $('.t', stNow).textContent = t.name; $('.s', stNow).textContent = t.song; $('.a', stNow).textContent = t.artist;
      if (stageReady) setRoom(t.rgb);
    };
    (pre.decode ? pre.decode() : Promise.resolve()).then(go, go);
  }
  /* ---------------- the frame ---------------- */


  function frame(now) {
    raf = 0;
    var dt = lastT ? Math.min(100, now - lastT) : 16; lastT = now;
    var y = window.scrollY;
    theatreVisible = y < M.showEnd;
    root.classList.toggle('motion-idle', !pageVisible || !theatreVisible || layoutStill);
    if (!pageVisible || !theatreVisible || layoutStill) { lastT = 0; return; }
    if (y !== lastScrollY) { lastScrollY = y; scrollDirty = true; }
    var keep = false;

    /* progress through the acts */
    /* the opening follows the scroll softly, so a wheel step is a movement and not a jump */
    if (Math.abs(y - ys) > 2 * M.heroLen || Math.min(y, ys) > 1.2 * M.heroLen) ys = y;
    else ys += (y - ys) * (1 - Math.exp(-dt / 95));
    if (Math.abs(y - ys) < .4) ys = y; else keep = true;
    var t1 = c01(ys / M.heroLen), e1 = inOut(c01((t1 - .82) / .18));
    var t2 = c01((y - M.bridgeStart) / (M.bridgeEnd - M.bridgeStart));
    var q = c01((y - M.bridgeEnd) / M.sweepLen) * (NT - 1 + HOLD), p = Math.max(0, q - HOLD);
    var t3 = c01((y - M.sweepEnd) / M.b34Len);

    var pressOn = t2 < 1, worldsOn = t2 > .2 && t3 < .56, stageOn = t3 > 0;
    if (pressOn !== lastOn.press) { press.classList.toggle('on', pressOn); lastOn.press = pressOn; }
    if (worldsOn !== lastOn.worlds) { worldsL.classList.toggle('on', worldsOn); lastOn.worlds = worldsOn; }
    if (stageOn !== lastOn.stage) { stage.classList.toggle('on', stageOn); lastOn.stage = stageOn; }

    /* page progress around the pause control */

    /* ================= ACTS 1 + 2: the pressed disc ================= */
    if (pressOn) {
      var intro = introT0 ? c01((now - introT0) / 1600) : 1;
      if (intro < 1) keep = true;
      var A = G.hero, B = G.deck;
      var cx = lerp(A.cx, B.cx, e1), cy = lerp(A.cy, B.cy, e1), R = lerp(A.R, B.R, e1);
      var hr = lerp(A.hub, B.hub, e1);
      var hubPx = R * hr;
      if (t2 > 0) {
        var e2 = inOut(t2), sw = G.sweep;
        hubPx = lerp(hubPx, sw.d / 2, e2);
        cx = lerp(cx, sw.cx, e2); cy = lerp(cy, sw.cy, e2);
        R = lerp(R, Math.hypot(W, H) * 1.7, Math.pow(t2, 2.1));
        hr = hubPx / R;
      }
      var fade = (t1 > .70 ? 1 : 0) * (1 - sstep(.28, .82, t2));
      if (drawScene(t1, cx, cy, hubPx, ys === y)) keep = true;

      /* active track: whichever item holds the reading line */
      var k = -1;
      if (t1 > .86) {
        if (!phone) {
          var line = y + H * .5;
          for (var j = 0; j < M.items.length; j++) if (line >= M.items[j][0] && line < M.items[j][1]) { k = j; break; }
          if (k < 0 && M.items.length && line >= M.items[M.items.length - 1][1]) k = M.items.length - 1;
        } else {
          /* phones: each caption holds under the disc; it shows only while it is parked there */
          for (var j2 = 0; j2 < M.items.length; j2++) {
            var T = M.items[j2][0] - y, lh = M.items[j2][1] - M.items[j2][0];
            if (T <= G.capTop + 40 && T > G.capTop + M.items[j2][2] - lh + 24) { k = j2; break; }
          }
        }
      }
      var leftTracks = phone ? t2 > .02 : y >= M.trackEnd;
      if (leftTracks) k = -1;
      /* on a phone the words leave before they reach the Disc */
      heroCopy.style.opacity = phone ? (1 - sstep(.10, .38, t1)).toFixed(3) : '1';
      heroCopy.style.visibility = phone && t1 >= .38 ? 'hidden' : 'visible';
      if (k !== curK) {
        items.forEach(function (li, j) { li.classList.toggle('on', j === k); });
        curK = k;
      }
      if (phone) {
        var firstT = M.items.length ? M.items[0][0] - y : 1e9, lastB = M.items.length ? M.items[M.items.length - 1][1] - y : -1e9;
        root.style.setProperty('--headOp', firstT > G.capTop + 60 ? '1' : '0');
        root.style.setProperty('--alsoOp', (lastB < G.capTop + 140 && t2 < .08) ? '1' : '0');
      }
      /* the screen keeps the last feature while the reading line crosses the gap to the next one;
         it shows the default only before the first feature and at the hand-over to themes */
      var beforeFirst = t1 <= .86 || !M.items.length ||
        (phone ? M.items[0][0] - y > G.capTop + 40 : y + H * .5 < M.items[0][0]);
      if (k >= 0) hubK = k;
      else if (beforeFirst || leftTracks) hubK = -1;
      var want = hubK >= 0 ? items[hubK].dataset.img : beforeFirst && !leftTracks ? 'np-city-of-stars' : 'np-default-dark';
      setHub(want, !phone && leftTracks);

      /* the light: follows the pointer; scrolling turns it */
      var target = 2.62 + Math.max(0, y - .82 * M.heroLen) * (phone ? .0035 : .0011) + lerp(0, .3, e1) + (k >= 0 ? k * .18 : 0);
      if (t1 >= .82 && pointerAng !== null && now - pointerAt < 2600) {
        var pa = pointerAng; while (pa - target > Math.PI) pa -= 2 * Math.PI; while (pa - target < -Math.PI) pa += 2 * Math.PI;
        target = pa;
      }
      while (target - ang > Math.PI) target -= 2 * Math.PI;
      while (target - ang < -Math.PI) target += 2 * Math.PI;
      var da = target - ang;
      ang += da * Math.min(1, dt * .006);
      if (Math.abs(da) > .0008) keep = true;

      /* place the screen and the CSS stand-in */
      var hd = hubPx * 2;
      hub.style.width = hub.style.height = hd.toFixed(1) + 'px';
      hub.style.transform = t1 < .66 ? onScene(cx - hubPx / SHARE, cy - hubPx / SHARE, hd / SHARE, hd) : 'translate3d(' + (cx - hubPx).toFixed(1) + 'px,' + (cy - hubPx).toFixed(1) + 'px,0)';
      hub.style.setProperty('--hglow', (hd * .5 * sstep(.2, .9, t2)).toFixed(0) + 'px');
      /* a record looks the same all the way round, so turning its picture moves the light; it takes over unturned */
      var turn = (2.62 + lerp(0, .3, e1) - ang) * sstep(.82, 1, t1);
      var ds = R / .71 / 1200; /* the record is .71 of its picture, laid out 2400 px wide: only ever made smaller, so it stays sharp */
      discCss.style.transform = 'translate3d(' + (cx - 1200).toFixed(1) + 'px,' + (cy - 1200).toFixed(1) + 'px,0) scale(' + ds.toFixed(5) + ') rotate(' + turn.toFixed(4) + 'rad)';
      discCss.style.opacity = fade.toFixed(3);
      press.style.setProperty('--scrim', (1 - sstep(0, .6, t2)).toFixed(3));

    }

    /* ================= ACT 3: eight worlds ================= */
    var introOp = 1 - c01((q - .04) / .3);
    if (thIntro) thIntro.style.opacity = t2 > 0 ? introOp.toFixed(3) : '1';
    indexNav.classList.toggle('on', t2 > .92 && t3 < .3);
    if (worldsOn && scrollDirty) {
      worldsL.style.opacity = sstep(.2, .7, t2).toFixed(3);
      worldsL.style.setProperty('--hero', (t2 < 1 ? 1 : introOp).toFixed(3));
      var i = Math.min(Math.floor(p), NT - 2), f = p - i;
      var s = c01((f - .14) / .72);
      if (t3 > 0) { i = NT - 2; s = 1; }
      if (i !== worldCur) {
        worlds.forEach(function (w, n) { w.classList.toggle('is-cur', n === i); w.classList.toggle('is-next', n === i + 1); });
        worldCur = i;
        /* the images two worlds ahead start loading now */
        [i + 2, i + 3].forEach(function (n) { var im = worlds[n] && $('.disc', worlds[n]); if (im && im.loading === 'lazy') im.loading = 'eager'; });
      }
      worlds[i + 1].style.setProperty('--sweep', (s >= .999 ? 362 : s * 360).toFixed(2) + 'deg');
      /* each theme's words leave before the edge reaches them, and the next ones arrive after it has passed */
      worlds[i].style.setProperty('--infoOp', c01(1 - (s - .1) * 2.8).toFixed(3));
      worlds[i + 1].style.setProperty('--infoOp', c01((s - .55) * 2.4).toFixed(3));
      worldsL.classList.toggle('bridging', t2 < 1);
      var sh = s >= .5 ? i + 1 : i;
      if (sh !== worldShown) {
        indexBtns.forEach(function (b, n) { b.setAttribute('aria-current', String(n === sh)); });
        worldShown = sh;
      }
      if (!stageOn) setRoom(t2 > .5 ? THEMES[sh].rgb : ROSE);
      setHand(G.sweep.cx, G.sweep.cy, G.sweep.d / 2, s * 360, s > 0 && s < 1 && t3 === 0);
    } else if (!worldsOn && t3 === 0) {
      hand.classList.remove('on');
      if (t2 <= .5) setRoom(ROSE);
    }

    /* ================= ACT 4: the lit stage ================= */
    if (stageOn) {
      var wa = inOut(c01(t3 / .55)) * 360;
      var masked = t3 < .55;
      stage.classList.toggle('masked', masked);
      if (masked) { stage.style.setProperty('--wa', wa.toFixed(2) + 'deg'); setHand(G.sweep.cx, G.sweep.cy, G.sweep.d / 2, wa, wa > 0 && wa < 360); }
      else hand.classList.remove('on');

      var tb = inOut(c01((t3 - .42) / .58));
      var St = G.stage, Sw = G.sweep;
      var scx = lerp(Sw.cx, St.cx, tb), scy = lerp(Sw.cy, St.cy, tb), sd = lerp(Sw.d, St.d, tb);
      var lit = sstep(.15, 1, tb);
      stage.style.setProperty('--lit', lit.toFixed(3));
      stage.style.setProperty('--nowOp', sstep(.75, 1, tb).toFixed(3));
      placeScreen(stScreenLive, scx, scy, sd);
      placeScreen(stScreenMir, scx, scy, sd);
      placeScreen(stCase, scx, scy, sd / SHARE);
      stCase.style.opacity = sstep(.55, .95, tb).toFixed(3);

      var wasReady = stageReady;
      stageReady = t3 >= 1;
      if (!stageReady && shown !== 7) showTheme(7);
      if (stageReady && !wasReady) setRoom(THEMES[shown >= 0 ? shown : 7].rgb);
      if (!stageReady && !masked) setRoom(THEMES[7].rgb);

    } else {
      stageReady = false;
    }

    scrollDirty = false;

    if (keep && pageVisible) raf = requestAnimationFrame(frame);
    else lastT = 0;
  }

  /* ---------------- the rendered scene: 50 pictures of the camera rising, then the record alone ---------------- */
  var FR = [], LAST = 49, ALONE = 50, asked = false, sceneKey = '';
  function loadScene() {
    if (asked) return; asked = true;
    var step = phone ? 2 : 1, list = [], seen = {};
    [LAST, ALONE].concat([16, 7]).forEach(function (n) { if (typeof n === 'number') add(n); });
    [8, 4, 2, 1].forEach(function (s) { if (s >= step) for (var n = 0; n <= LAST; n += s) add(n); });
    function add(n) { if (!seen[n]) { seen[n] = 1; list.push(n); } }
    var at = 0;
    function next() {
      if (at >= list.length) return;
      var n = list[at++], im = new Image(); im.decoding = 'async';
      im.onload = function () { FR[n] = im; sceneKey = ''; scrollDirty = true; kick(); next(); }; im.onerror = next;
      im.src = 'img/scene/w' + (n < 10 ? '0' : '') + n + '.webp';
    }
    next(); next(); next(); next();
  }
  function nearest(n) { for (var d = 0; d <= LAST; d++) { if (n - d >= 0 && FR[n - d]) return n - d; if (n + d <= LAST && FR[n + d]) return n + d; } return -1; }
  /* where the round screen's square lies in each picture (top left, top right, bottom right, bottom left; share of the picture) */
  var QUADS = /*quads*/[[0.34444,0.36599,0.60721,0.334,0.66817,0.53014,0.38017,0.5688],[0.34445,0.36594,0.60725,0.33396,0.66814,0.5303,0.38014,0.56894],[0.3445,0.36581,0.60737,0.33385,0.66807,0.53076,0.38004,0.56936],[0.34457,0.3656,0.60757,0.33368,0.66795,0.53151,0.37989,0.57003],[0.34468,0.36532,0.60785,0.33344,0.66777,0.53253,0.37968,0.57094],[0.34481,0.36496,0.6082,0.33316,0.66756,0.53382,0.37942,0.57208],[0.34496,0.36454,0.60862,0.33284,0.6673,0.53536,0.37911,0.57344],[0.34514,0.36406,0.6091,0.33249,0.667,0.53715,0.37875,0.57499],[0.34534,0.36354,0.60964,0.33212,0.66665,0.53915,0.37835,0.57672],[0.34557,0.36297,0.61024,0.33174,0.66627,0.54137,0.37791,0.57861],[0.34581,0.36237,0.6109,0.33137,0.66584,0.54379,0.37743,0.58064],[0.34608,0.36174,0.61161,0.33101,0.66538,0.5464,0.37692,0.5828],[0.34637,0.36109,0.61236,0.33068,0.66488,0.54917,0.37638,0.58507],[0.34667,0.36042,0.61316,0.33039,0.66434,0.5521,0.37582,0.58743],[0.34699,0.35976,0.614,0.33015,0.66377,0.55517,0.37523,0.58986],[0.34733,0.3591,0.61488,0.32997,0.66316,0.55836,0.37462,0.59234],[0.34768,0.35845,0.61579,0.32985,0.66252,0.56167,0.374,0.59487],[0.34805,0.35782,0.61673,0.32982,0.66185,0.56506,0.37336,0.59741],[0.34843,0.35721,0.61769,0.32987,0.66116,0.56853,0.37272,0.59996],[0.34882,0.35663,0.61868,0.33002,0.66043,0.57206,0.37206,0.6025],[0.34922,0.3561,0.61969,0.33027,0.65968,0.57563,0.3714,0.60502],[0.34963,0.35561,0.62071,0.33062,0.6589,0.57922,0.37074,0.6075],[0.35005,0.35517,0.62175,0.33107,0.65811,0.58282,0.37008,0.60994],[0.35048,0.35478,0.62279,0.33163,0.6573,0.58642,0.36943,0.61231],[0.35092,0.35445,0.62384,0.33231,0.65647,0.58999,0.36877,0.61461],[0.35136,0.35418,0.62489,0.33308,0.65563,0.59352,0.36813,0.61684],[0.3518,0.35397,0.62593,0.33396,0.65478,0.59699,0.36749,0.61898],[0.35224,0.35382,0.62697,0.33494,0.65392,0.6004,0.36687,0.62102],[0.35269,0.35374,0.62799,0.33602,0.65306,0.60372,0.36626,0.62297],[0.35313,0.35373,0.629,0.33718,0.6522,0.60695,0.36566,0.62482],[0.35357,0.35377,0.62999,0.33841,0.65135,0.61008,0.36508,0.62655],[0.35401,0.35388,0.63097,0.33972,0.6505,0.61309,0.36452,0.62819],[0.35444,0.35404,0.63191,0.34108,0.64967,0.61597,0.36398,0.62971],[0.35487,0.35426,0.63283,0.34249,0.64885,0.61872,0.36346,0.63113],[0.35528,0.35452,0.63371,0.34392,0.64805,0.62132,0.36296,0.63243],[0.35568,0.35482,0.63456,0.34538,0.64727,0.62379,0.36248,0.63363],[0.35607,0.35516,0.63537,0.34684,0.64652,0.6261,0.36203,0.63473],[0.35645,0.35553,0.63614,0.34828,0.6458,0.62825,0.36161,0.63573],[0.3568,0.35591,0.63687,0.3497,0.64512,0.63024,0.36121,0.63663],[0.35714,0.35631,0.63754,0.35107,0.64447,0.63208,0.36084,0.63743],[0.35746,0.35671,0.63817,0.35239,0.64387,0.63374,0.3605,0.63814],[0.35775,0.3571,0.63874,0.35362,0.64332,0.63524,0.36019,0.63877],[0.35801,0.35747,0.63926,0.35477,0.64282,0.63657,0.35991,0.63932],[0.35825,0.35782,0.63972,0.3558,0.64237,0.63773,0.35966,0.63978],[0.35846,0.35815,0.64011,0.35672,0.64198,0.63874,0.35945,0.64018],[0.35863,0.35842,0.64044,0.35749,0.64166,0.63956,0.35928,0.64049],[0.35877,0.35864,0.6407,0.35811,0.6414,0.64019,0.35914,0.64073],[0.35887,0.35876,0.64089,0.35852,0.6412,0.64062,0.35903,0.64086],[0.35893,0.3588,0.64101,0.35874,0.64109,0.64084,0.35897,0.6409],[0.35895,0.35895,0.64105,0.35895,0.64105,0.64105,0.35895,0.64105]]/*end*/;
  var fShown = 0;
  /* true while the picture is still settling */
  function drawScene(t1, cx, cy, hubPx, settled) {
    var off = 1 - sstep(.76, .82, t1), D = 2 * hubPx / SHARE, S = sceneCv.width;
    /* as many pixels as the screen really has there, in steps so that it is not made anew all the time */
    var need = Math.min(phone ? 1600 : 2400, Math.max(800, Math.ceil(D * Math.min(3, window.devicePixelRatio || 1) / 200) * 200));
    if (S !== need) { S = sceneCv.width = sceneCv.height = need; sceneCx.imageSmoothingQuality = 'high'; sceneKey = ''; }
    scene.style.opacity = off.toFixed(3); scene.style.visibility = off > 0 ? 'visible' : 'hidden';
    if (t1 > 0) loadScene();
    var f = c01((t1 - .06) / .58) * LAST, moving = false;
    if (settled) { /* at rest it stands on one clean picture */
      var r = Math.round(f), d = r - fShown;
      if (Math.abs(d) > .02) { fShown += d * .25; moving = true; } else fShown = r;
    } else fShown = f;
    if (off <= 0) return false;
    scene.style.width = scene.style.height = D.toFixed(1) + 'px';
    scene.style.transform = 'translate3d(' + (cx - D / 2).toFixed(1) + 'px,' + (cy - D / 2).toFixed(1) + 'px,0)';
    var a = Math.floor(fShown), mixIn = fShown - a, i = nearest(a);
    if (i !== a) { fShown = Math.max(0, i); mixIn = 0; moving = false; } /* not loaded yet: screen and picture stay together */
    scene.classList.toggle('live', i >= 0 && fShown > .02); /* the very first picture is the large one */
    var gone = sstep(.65, .76, t1), key = fShown.toFixed(2) + ' ' + gone.toFixed(3);
    if (key !== sceneKey && i >= 0) {
      sceneKey = key;
      sceneCx.globalAlpha = 1; sceneCx.drawImage(FR[i], 0, 0, S, S);
      if (mixIn > .02 && FR[a + 1]) { sceneCx.globalAlpha = mixIn; sceneCx.drawImage(FR[a + 1], 0, 0, S, S); }
      if (gone > 0 && FR[ALONE]) { sceneCx.globalAlpha = gone; sceneCx.drawImage(FR[ALONE], 0, 0, S, S); }
    }
    return moving;
  }
  /* the live screen laid exactly over the rendered one: the page's own sharp picture, in the scene's perspective */
  function onScene(x0, y0, D, d) {
    var a = Math.min(LAST, Math.floor(fShown)), m = fShown - a, A = QUADS[a], B = QUADS[Math.min(LAST, a + 1)], p = [];
    for (var n = 0; n < 8; n++) p.push((n % 2 ? y0 : x0) + lerp(A[n], B[n], m) * D);
    var dx1 = p[2] - p[4], dx2 = p[6] - p[4], dx3 = p[0] - p[2] + p[4] - p[6], dy1 = p[3] - p[5], dy2 = p[7] - p[5], dy3 = p[1] - p[3] + p[5] - p[7];
    var det = dx1 * dy2 - dx2 * dy1, g = (dx3 * dy2 - dx2 * dy3) / det, h = (dx1 * dy3 - dx3 * dy1) / det;
    var v = [(p[2] - p[0] + g * p[2]) / d, (p[3] - p[1] + g * p[3]) / d, 0, g / d, (p[6] - p[0] + h * p[6]) / d, (p[7] - p[1] + h * p[7]) / d, 0, h / d, 0, 0, 1, 0, p[0], p[1], 0, 1];
    return 'matrix3d(' + v.map(function (z) { return z.toFixed(9); }).join(',') + ')';
  }

  function placeScreen(el, x, y, d) {
    el.style.width = el.style.height = d.toFixed(1) + 'px';
    el.style.transform = 'translate3d(' + (x - d / 2).toFixed(1) + 'px,' + (y - d / 2).toFixed(1) + 'px,0)';
  }
  function setHand(x, y, r, deg, on) {
    hand.style.setProperty('--hx', x.toFixed(1) + 'px');
    hand.style.setProperty('--hy', y.toFixed(1) + 'px');
    hand.style.setProperty('--hr', r.toFixed(1) + 'px');
    hand.style.setProperty('--ha', deg.toFixed(2) + 'deg');
    hand.classList.toggle('on', !!on);
  }

  function kick() { if (!raf) { raf = requestAnimationFrame(frame); } }

  /* ---------------- input ---------------- */
  window.addEventListener('scroll', function () { scrollDirty = true; kick(); }, { passive: true });
  var rzT = 0;
  window.addEventListener('resize', function () {
    clearTimeout(rzT);
    rzT = setTimeout(function () {
      measure(); kick();
    }, 120);
  });
  window.addEventListener('pointermove', function (e) {
    if (e.pointerType !== 'mouse' || !fineMQ.matches || !lastOn.press) return;
    var y = window.scrollY, t1 = c01(y / M.heroLen), e1 = inOut(c01((t1 - .82) / .18));
    var cx = lerp(G.hero.cx, G.deck.cx, e1), cy = lerp(G.hero.cy, G.deck.cy, e1);
    pointerAng = Math.atan2(-(e.clientY - cy), e.clientX - cx);
    pointerAt = performance.now();
    kick();
  }, { passive: true });
  document.addEventListener('visibilitychange', function () {
    pageVisible = !document.hidden;
    root.classList.toggle('motion-idle', !pageVisible || layoutStill || !theatreVisible);
    if (raf) cancelAnimationFrame(raf);
    raf = 0; lastT = 0;
    if (pageVisible) kick();
  });
  reduceMQ.addEventListener && reduceMQ.addEventListener('change', function () { location.reload(); });

  /* theme index: land just after the sweep into theme k has finished */
  function themeTop(k) {
    return M.bridgeEnd + M.sweepLen * (k === 0 ? HOLD * .7 : HOLD + k - 1 + .9) / (NT - 1 + HOLD);
  }
  indexBtns.forEach(function (b) {
    b.addEventListener('click', function () {
      var k = +b.dataset.i;
      var y = themeTop(k);
      window.scrollTo({ top: Math.round(y), behavior: 'smooth' });
    });
  });

  /* in-page links land on the frame that tells that part best */
  function jump(hash) {
    if (layoutStill) return false;
    var y = null, focus = null;
    if (hash === '#top') { y = 0; focus = $('#hero-title'); }
    else if (hash === '#tracklist') { y = phone ? docTop(tracksSec) + H * .1 : M.items[0][0] + (M.items[0][1] - M.items[0][0]) / 2 - H * .5; focus = $('#tl-title'); }
    else if (hash === '#themes') { y = M.bridgeEnd; focus = $('#th-title'); }
    else if (hash === '#install') {
      focus = $('#close-title');
      y = Math.min(M.showEnd - H, docTop(focus) - $('.bar').offsetHeight - 16);
    }
    if (y === null) return false;
    window.scrollTo({ top: Math.round(y), behavior: 'smooth' });
    if (focus) { focus.setAttribute('tabindex', '-1'); focus.focus({ preventScroll: true }); }
    if (history.replaceState) history.replaceState(null, '', hash);
    return true;
  }
  $$('a[href^="#"]').forEach(function (a) {
    a.addEventListener('click', function (e) {
      var h = a.getAttribute('href');
      if (h === '#main') return;
      if (jump(h)) e.preventDefault();
    });
  });

  /* ---------------- go ---------------- */
  measure();
  introT0 = layoutStill ? 0 : performance.now();
  setTimeout(function () { root.classList.remove('intro'); }, 2600);
  /* fonts and late images can move the text: measure again once they settle */
  if (document.fonts && document.fonts.ready) document.fonts.ready.then(function () { measure(); kick(); });
  window.addEventListener('load', function () { measure(); kick(); setTimeout(function () { if (!layoutStill) loadScene(); }, 1800); });
  restoreInitialHash();
  kick();
  }
  if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', start, { once: true });
  else start();
})();

/* phone: the header Get diskOS appears once the hero's own button has scrolled out above the viewport (css .cta-on) */
(function () {
  'use strict';
  function startHeader() {
  var bar = document.querySelector('.bar'), hero = document.querySelector('.act-hero .actions .btn');
  if (!bar || !hero) return;
  if (!('IntersectionObserver' in window)) { bar.classList.add('cta-on'); return; }
  var bottom = 0, measureRaf = 0;
  function update() { bar.classList.toggle('cta-on', window.scrollY >= bottom - 56); }
  function measureHero() {
    measureRaf = 0;
    bottom = hero.getBoundingClientRect().bottom + window.scrollY;
    update();
  }
  function scheduleMeasure() { if (!measureRaf) measureRaf = requestAnimationFrame(measureHero); }
  /* A jump can skip the intersecting state; scroll updates use the cached document position. */
  new IntersectionObserver(scheduleMeasure, { rootMargin: '-56px 0px 0px 0px' }).observe(hero);
  window.addEventListener('scroll', update, { passive: true });
  window.addEventListener('resize', scheduleMeasure);
  window.addEventListener('load', scheduleMeasure);
  document.addEventListener('diskos-layout', scheduleMeasure);
  if (document.fonts && document.fonts.ready) document.fonts.ready.then(scheduleMeasure);
  measureHero();
  }
  if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', startHeader, { once: true });
  else startHeader();
})();
