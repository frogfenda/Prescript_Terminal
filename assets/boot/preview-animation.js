// Preview of reference/emblem-fit-closed.svg. The source paths never change.
// All geometry is in its original 2170 x 725 coordinate system.
(() => {
  'use strict';
  const svg = document.querySelector('#screen > svg');
  const ns = 'http://www.w3.org/2000/svg';
  const $ = id => document.getElementById(id);
  const make = (tag, attrs = {}, parent = svg) => {
    const node = document.createElementNS(ns, tag);
    for (const [key, value] of Object.entries(attrs)) node.setAttribute(key, value);
    parent.append(node);
    return node;
  };
  const clamp = x => Math.max(0, Math.min(1, x));
  const ease = x => x * x * x * (x * (x * 6 - 15) + 10);
  const progress = (t, start, end) => ease(clamp((t - start) / (end - start)));
  const alpha = (node, value) => node.setAttribute('opacity', value.toFixed(6));
  const defs = svg.querySelector('defs');
  svg.setAttribute('preserveAspectRatio', 'xMidYMid meet');
  svg.setAttribute('role', 'img');
  svg.setAttribute('aria-label', '松散红绳从两侧牵入月弧，月弧接续点亮，手指与花朵由暗渐亮，闪光峰值后柔和回落，两侧文字淡出后定格');

  const haloGains = [];
  function light(id, layers) {
    const filter = make('filter', {id, x: 0, y: 0, width: 2170, height: 725,
      filterUnits: 'userSpaceOnUse', 'color-interpolation-filters': 'sRGB'}, defs);
    layers.forEach(([radius, gain, color], index) => {
      make('feGaussianBlur', {in: 'SourceAlpha', stdDeviation: radius, result: `blur-${index}`}, filter);
      const transfer = make('feComponentTransfer', {in: `blur-${index}`, result: `alpha-${index}`}, filter);
      const node = make('feFuncA', {type: 'linear', slope: gain}, transfer);
      haloGains.push({node, gain});
      make('feFlood', {'flood-color': color, result: `color-${index}`}, filter);
      make('feComposite', {in: `color-${index}`, in2: `alpha-${index}`, operator: 'in', result: `halo-${index}`}, filter);
    });
    const merge = make('feMerge', {}, filter);
    layers.forEach((_, index) => make('feMergeNode', {in: `halo-${index}`}, merge));
    // The untouched source is always on top; only the surrounding light is blurred.
    make('feMergeNode', {in: 'SourceGraphic'}, merge);
  }
  // Reference: a bright cream core, a warm gold rim, and a broad amber falloff.
  // Radii are in the original SVG coordinates (~5.1 units per screen pixel).
  light('preview-gold-light', [[25, 2.2, '#aa8245'], [10, 1.85, '#ddba7b'], [4.5, 1.1, '#fff1cb']]);
  light('preview-hand-light', [[28, 1.7, '#a57d42'], [10, 1.3, '#d6b174'], [4, .85, '#f4dfb3']]);
  light('preview-blue-light', [[20, 1, '#bb9858'], [7, .4, '#d9b47b'], [4, .24, '#83caff']]);
  light('preview-point-light', [[11, .8, '#ffe3a2']]);
  light('preview-thread-light', [[3, .5, '#a93328']]);

  let selectedGlow = 1;
  function applyGlow(multiplier = 1) {
    haloGains.forEach(({node, gain}) => node.setAttribute('slope', (gain * selectedGlow * multiplier).toFixed(5)));
  }
  function glowStrength(amount) {
    selectedGlow = Number(amount);
    $('glow-value').textContent = `${Math.round(Number(amount) * 100)}%`;
    render(window.bootPreview ? window.bootPreview.time : 0);
  }

  const flashFilter = make('filter', {id: 'preview-flash-core', x: 0, y: 0, width: 2170, height: 725,
    filterUnits: 'userSpaceOnUse', 'color-interpolation-filters': 'sRGB'}, defs);
  const transfer = make('feComponentTransfer', {in: 'SourceGraphic'}, flashFilter);
  const coreGains = ['R', 'G', 'B'].map(channel => make('feFunc' + channel, {type: 'linear', slope: 1}, transfer));

  const emblem = make('g', {id: 'preview-emblem'});
  const glowGroups = [];
  function illuminatedGroup(color, parent = emblem) {
    const group = make('g', {'data-light': color}, parent);
    glowGroups.push(group);
    return group;
  }
  function revealMoon(sourceId, radius) {
    const mask = make('mask', {id: sourceId + '-reveal', x: 0, y: 0, width: 2170, height: 725,
      maskUnits: 'userSpaceOnUse', maskContentUnits: 'userSpaceOnUse', style: 'mask-type:alpha'}, defs);
    const guide = make('path', {d: `M978 204 A${radius} ${radius} 0 1 0 1194 204`,
      fill: 'none', stroke: 'none'}, defs);
    const length = guide.getTotalLength();
    const bottom = guide.getPointAtLength(length / 2);
    const pens = [-1, 1].map(side => {
      const pen = make('path', {d: `M${side < 0 ? 978 : 1194} 204 A${radius} ${radius} 0 0 ${side < 0 ? 0 : 1} ${bottom.x} ${bottom.y}`,
        fill: 'none', stroke: '#fff', 'stroke-width': 34, 'stroke-linecap': 'round'}, mask);
      const distance = pen.getTotalLength();
      pen.setAttribute('stroke-dasharray', `${distance} ${distance + 100}`);
      return {pen, distance};
    });
    const group = illuminatedGroup('gold');
    const reveal = make('g', {mask: `url(#${mask.id})`}, group);
    reveal.append($(sourceId));
    return {pens, maskId: mask.id, reveal};
  }
  const outer = revealMoon('moon-outer', 232.96);
  const inner = revealMoon('moon-inner', 204.38);

  // A feathered field lights the existing hand from wrist to fingertip.
  // It affects the closure and every hand detail together.
  const gradient = make('linearGradient', {id: 'preview-hand-field', gradientUnits: 'userSpaceOnUse',
    x1: 0, x2: 0, y1: 560, y2: 680}, defs);
  make('stop', {offset: 0, 'stop-color': '#fff', 'stop-opacity': 0}, gradient);
  make('stop', {offset: 1, 'stop-color': '#fff', 'stop-opacity': 1}, gradient);
  const handMask = make('mask', {id: 'preview-hand-reveal', x: 0, y: 0, width: 2170, height: 725,
    maskUnits: 'userSpaceOnUse', maskContentUnits: 'userSpaceOnUse', style: 'mask-type:alpha'}, defs);
  make('rect', {width: 2170, height: 725, fill: 'url(#preview-hand-field)'}, handMask);
  const handLight = illuminatedGroup('hand');
  const hand = make('g', {mask: 'url(#preview-hand-reveal)'}, handLight);
  hand.append($('hand-outline'), $('fingertip-closure'));

  const flower = illuminatedGroup('blue');
  const flowerCore = make('g', {}, flower);
  const petals = Array.from({length: 5}, (_, n) => {
    const wrapper = make('g', {}, flowerCore);
    wrapper.append($('petal-' + n));
    return wrapper;
  });
  const pivots = [[1090, 110], [1050, 146], [1120, 146], [1046, 158], [1126, 158]];
  const angles = [-7, -8, 8, -6, 6];

  const pixel = 2170 / 428;
  const threads = make('g', {id: 'preview-threads', fill: 'none', stroke: '#c44d42',
    'stroke-linecap': 'round'});
  const backRopes = make('g', {filter: 'url(#preview-thread-light)'}, threads);
  const ropeEdges = make('g', {}, threads);
  const frontRopes = make('g', {filter: 'url(#preview-thread-light)'}, threads);
  const threadPaths = [];
  for (const side of [-1, 1]) for (let pair = 0; pair < 3; pair++) for (const sign of [-1, 1]) {
    const path = make('path', {'data-strand': `${side}:${pair}:${sign}`, 'stroke-width': pixel * .9,
      stroke: '#8d2821'}, backRopes);
    const edge = make('path', {'stroke-width': pixel * 1.9, stroke: '#000'}, ropeEdges);
    const front = make('path', {'stroke-width': pixel * 1.05, stroke: '#d54734'}, frontRopes);
    threadPaths.push({path, edge, front, side, pair, sign});
  }
  svg.insertBefore(threads, emblem);

  // Same fixed-seed value noise and normal/depth weaving as ui_menu_ropes.h.
  // Continuous noise preserves loose crossings without random changes between frames.
  function ropeNoise(x, time, channel) {
    const ix = Math.floor(x), it = Math.floor(time);
    const value = (column, tick) => {
      let h = (0x6d2b79f5 ^ Math.imul(column, 0x9e3779b9) ^ Math.imul(tick & 255, 0x85ebca6b)
        ^ Math.imul(channel, 0xc2b2ae35)) >>> 0;
      h ^= h >>> 16; h = Math.imul(h, 0x7feb352d) >>> 0;
      h ^= h >>> 15; h = Math.imul(h, 0x846ca68b) >>> 0; h ^= h >>> 16;
      return (h & 65535) / 32767.5 - 1;
    };
    const sx = ease(x - ix), st = ease(time - it);
    const a = value(ix, it), b = value(ix + 1, it), c = value(ix, it + 1), d = value(ix + 1, it + 1);
    return (a + (b-a) * sx) * (1-st) + (c + (d-c) * sx) * st;
  }
  function ropeSample(u, t, side, pair, sign) {
    const axisClock = t * .22 + (side > 0 ? 31.7 : 0);
    const clock = axisClock + pair * 8.73;
    const phases = [0, 1.73, 4.4], cycles = [1.10, 1.58, .83];
    const slack = 1 - progress(t, .4, 1.18) * .28;
    // Each strand lands on a different position of the actual moon curve.
    // The narrow end remains a small bundle instead of collapsing to one tip.
    const landing = .20 + pair * .024 + sign * .006;
    const branch = outer.pens[side < 0 ? 0 : 1];
    const end = branch.pen.getPointAtLength(branch.distance * landing);
    const endX = side < 0 ? end.x : 2170 - end.x;
    const span = endX + 40;
    const p0 = (side < 0 ? 438 : 410) + 16 * ropeNoise(0, axisClock, 4);
    const p1 = p0 + 36 + 22 * ropeNoise(1, axisClock, 4);
    const p2 = end.y + 40 + 15 * ropeNoise(2, axisClock, 4);
    const p3 = end.y;
    const v = 1 - u;
    const x = -40 + span * u;
    const y = v*v*v*p0 + 3*v*v*u*p1 + 3*v*u*u*p2 + u*u*u*p3;
    const dy = 3*v*v*(p1-p0) + 6*v*u*(p2-p1) + 3*u*u*(p3-p2);
    const length = Math.hypot(span, dy);
    const phase = u * cycles[pair] * Math.PI * 2 + t * .68 + phases[pair]
      + ropeNoise(u * 2.3, clock, 1) * 1.05 + ropeNoise(u * 2, clock + pair * 1.7, 5) * .4;
    // Broad, slack crossings taper into a short section of the moon edge.
    // Keep each strand's pixel-compensated stroke independent of this envelope.
    const envelope = 1.75 * Math.pow(1 - u, 1.1);
    const amplitude = pixel * (4.1 + pair * .5) * slack * (1 + .14 * ropeNoise(u * 2.1, clock, 0));
    const sway = pixel * .9 * ropeNoise(u * 1.8, clock, 2);
    const weave = (sign * amplitude * Math.cos(phase) + sway + (pair - 1) * pixel * .9) * envelope;
    const px = x + dy / length * weave;
    return {x: side < 0 ? px : 2170-px, y: y - span / length * weave, depth: sign * Math.sin(phase)};
  }
  function drawRope(item, t, begin, end) {
    if (end - begin <= .00001) {
      for (const node of [item.path, item.edge, item.front]) node.setAttribute('d', '');
      return;
    }
    const sample = u => ropeSample(u, t, item.side, item.pair, item.sign);
    const points = [sample(begin)];
    for (let n=Math.floor(begin*48)+1;n<Math.ceil(end*48);n++) points.push(sample(n/48));
    points.push(sample(end));
    const move = point => `M${point.x.toFixed(3)} ${point.y.toFixed(3)}`;
    let full = move(points[0]), foreground = '', joined = false;
    for (let i=0;i<points.length-1;i++) {
      const a=points[Math.max(0,i-1)], b=points[i], c=points[i+1], d=points[Math.min(points.length-1,i+2)];
      const curve = `C${(b.x+(c.x-a.x)/6).toFixed(3)} ${(b.y+(c.y-a.y)/6).toFixed(3)} `
        + `${(c.x-(d.x-b.x)/6).toFixed(3)} ${(c.y-(d.y-b.y)/6).toFixed(3)} ${c.x.toFixed(3)} ${c.y.toFixed(3)}`;
      full += curve;
      if (b.depth + c.depth >= 0) {
        foreground += (joined ? '' : move(b)) + curve;
        joined = true;
      } else joined = false;
    }
    item.path.setAttribute('d', full);
    item.edge.setAttribute('d', foreground);
    item.front.setAttribute('d', foreground);
  }

  // Reuse the original five-pixel letterforms as vector paths, with no font dependency.
  const glyphs = {
    A:[14,17,17,31,17,17,17], C:[14,17,16,16,16,17,14], D:[30,17,17,17,17,17,30],
    E:[31,16,16,30,16,16,31], F:[31,16,16,30,16,16,16], H:[17,17,17,31,17,17,17],
    I:[14,4,4,4,4,4,14], L:[16,16,16,16,16,16,31], M:[17,27,21,21,17,17,17],
    N:[17,25,25,21,19,19,17], O:[14,17,17,17,17,17,14], P:[30,17,17,30,16,16,16],
    R:[30,17,17,30,20,18,17], S:[15,16,16,14,1,1,30], T:[31,4,4,4,4,4,4],
    W:[17,17,17,21,21,27,17], X:[17,17,10,4,10,17,17], Y:[17,17,10,4,4,4,4]
  };
  const captions = make('g', {id: 'preview-captions', fill: '#c8af76', transform: 'scale(5.070093457943925)'});
  for (const [text, left, top] of [['PRESCRIPT',36,62], ['TERMINAL',40,77], ['THE INDEX',309,62], ['WILL OF THE CITY',287,77]]) {
    let lettering = '';
    [...text].forEach((letter, index) => (glyphs[letter] || []).forEach((bits, y) => {
      for (let x=0;x<5;x++) if (bits & (16>>x)) lettering += `M${left+index*7+x} ${top+y}h1v1h-1Z`;
    }));
    const path = make('path', {d: lettering}, captions);
    make('title', {}, path).textContent = text;
  }
  make('path', {d: 'M31 49H109 M31 94H109 M296 49H397 M296 94H397', fill: 'none',
    stroke: '#bba472', 'stroke-width': .95, opacity: .54}, captions);
  make('rect', {x: 24, y: 48, width: 2, height: 2, fill: '#a42b23'}, captions);
  const points = outer.pens.map((_, index) => make('circle', {id: `preview-point-${index}`,
    r: 4.2, fill: '#fff2c4', filter: 'url(#preview-point-light)'}, emblem));

  function glow(enabled) {
    glowGroups.forEach(node => enabled
      ? node.setAttribute('filter', `url(#preview-${node.dataset.light}-light)`)
      : node.removeAttribute('filter'));
  }
  function render(time) {
    const t = Math.max(0, Math.min(4, time));
    const outerP = progress(t, .58, 1.84), innerP = progress(t, .72, 1.98);
    for (const [moon, p] of [[outer, outerP], [inner, innerP]]) {
      moon.pens.forEach(({pen, distance}) => {
        pen.setAttribute('stroke-dashoffset', (distance * (1 - p)).toFixed(5));
        alpha(pen, p === 0 ? 0 : 1);
      });
      // A completed reveal needs no mask; the original vector remains in place.
      if (p === 1) moon.reveal.removeAttribute('mask');
      else moon.reveal.setAttribute('mask', `url(#${moon.maskId})`);
    }
    const handP = progress(t, .95, 2.24);
    const lead = 640 - 610 * handP;
    gradient.setAttribute('y1', (lead - 60).toFixed(4));
    gradient.setAttribute('y2', (lead + 60).toFixed(4));
    if (handP === 1) hand.removeAttribute('mask');
    else hand.setAttribute('mask', 'url(#preview-hand-reveal)');
    petals.forEach((node, index) => {
      const p = progress(t, 1.60 + index * .035, 2.45 + index * .035);
      const [x, y] = pivots[index];
      const scale = .80 + .20 * p;
      node.setAttribute('transform', `translate(${x} ${y}) rotate(${angles[index] * (1-p)}) scale(${scale}) translate(${-x} ${-y})`);
      alpha(node, p);
    });
    // One continuous emergence from shadow, one 200% crest, then a soft landing.
    // The feeling of surfacing comes entirely from exposure, without a ring or size pulse.
    const peak = 2.75;
    const brightness = t < 2.42 ? .32 + .46 * progress(t, .33, 2.42)
      : t <= peak ? .78 + 1.22 * progress(t, 2.42, peak)
      : 2 - progress(t, peak, 3.62);
    applyGlow(brightness);
    coreGains.forEach(node => node.setAttribute('slope', brightness.toFixed(6)));
    for (const node of [outer.reveal, inner.reveal, hand, flowerCore]) {
      if (brightness === 1) node.removeAttribute('filter');
      else node.setAttribute('filter', 'url(#preview-flash-core)');
    }
    const scale = .985 + .015 * progress(t, .15, 2.59);
    emblem.setAttribute('transform', `translate(1086 365) scale(${scale}) translate(-1086 -365)`);
    threadPaths.forEach(item => {
      const delay = item.pair * .025 + (item.side > 0 ? .03 : 0) + (item.sign > 0 ? .009 : 0);
      const reach = progress(t, .06 + delay, .94 + delay);
      const release = progress(t, 1.02 + delay, 1.72 + delay);
      drawRope(item, t, release, reach);
    });
    alpha(threads, progress(t, .06, .4) * (1 - progress(t, 1.08, 1.78)) * .9);
    alpha(captions, progress(t, 1.65, 2.5) * (1 - progress(t, 3.42, 3.95)) * .76);
    points.forEach((point, index) => {
      const {pen, distance} = outer.pens[index];
      const position = pen.getPointAtLength(distance * outerP);
      point.setAttribute('cx', position.x);
      point.setAttribute('cy', position.y);
      alpha(point, progress(t, .62, .9) * (1 - progress(t, 1.5, 1.88)) * .9);
    });
  }

  const duration = 4;
  let time = 0, playing = false, previous = null, frame = 0;
  const phaseNames = ['红绳牵入', '月弧接续', '暗处浮现', '闪光回落', '最终定格'];
  const phaseItems = [...document.querySelectorAll('.phases li')];
  function paint() {
    const t = Math.min(duration, time);
    render(t);
    $('timeline').value = t;
    $('time').textContent = `${t.toFixed(2)} / ${duration.toFixed(2)} s`;
    const index = t < .58 ? 0 : t < 1.45 ? 1 : t < 2.42 ? 2 : t < 3.62 ? 3 : 4;
    $('phase').textContent = phaseNames[index];
    phaseItems.forEach((node, n) => node.classList.toggle('active', n === index));
    $('toggle').textContent = playing ? '暂停' : '播放';
  }
  function tick(now) {
    if (!playing) return;
    if (previous !== null) time += Math.max(0, now - previous) / 1000 * Number($('speed').value);
    previous = now;
    if (time >= duration) {
      if ($('loop').checked) {
        if (time >= duration + .8) time %= duration + .8;
      } else {
        time = duration;
        playing = false;
      }
    }
    paint();
    if (playing) frame = requestAnimationFrame(tick);
  }
  function pause() {
    playing = false;
    previous = null;
    cancelAnimationFrame(frame);
    paint();
  }
  function play() {
    if (playing) return;
    if (time >= duration) time = 0;
    playing = true;
    previous = null;
    paint();
    frame = requestAnimationFrame(tick);
  }
  function seek(t) {
    pause();
    time = Math.max(0, Math.min(duration, Number(t)));
    paint();
  }
  $('toggle').addEventListener('click', () => playing ? pause() : play());
  $('replay').addEventListener('click', () => {seek(0); play();});
  $('hold').addEventListener('click', () => seek(duration));
  $('timeline').addEventListener('input', event => seek(event.target.value));
  $('size').addEventListener('change', event => $('screen').classList.toggle('native', event.target.value === 'native'));
  $('glow').addEventListener('change', event => glow(event.target.checked));
  $('glow-strength').addEventListener('input', event => glowStrength(event.target.value));
  document.addEventListener('visibilitychange', () => {previous = null;});
  document.addEventListener('keydown', event => {
    if (/INPUT|SELECT|BUTTON/.test(event.target.tagName) || event.altKey || event.ctrlKey || event.metaKey) return;
    if (event.code === 'Space') {event.preventDefault(); playing ? pause() : play();}
    if (event.code === 'KeyR') {seek(0); play();}
    if (event.code === 'ArrowLeft' || event.code === 'ArrowRight') {
      event.preventDefault(); seek(time + (event.code === 'ArrowRight' ? 1 : -1) / 60);
    }
  });
  window.bootPreview = {seek, play, pause, render, duration,
    get time() {return Math.min(duration, time);}, get playing() {return playing;}};
  glow(true);
  glowStrength($('glow-strength').value);
  if (matchMedia('(prefers-reduced-motion: reduce)').matches) seek(duration);
  else {paint(); play();}
})();
