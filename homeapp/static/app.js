// Home control for the lamp (docs/home-app.md). The server holds the state;
// this page edits it, previews it, and shares changes over a WebSocket.

const OFFSET = [0, 28, 48];                  // first zone id - 1 of each chain
const RING_RADII = { 1: [1.05, 1.17], 2: [1.27, 1.5] };   // drawing radii outside the front disc
const COOL_TINT = [0.92, 0.96, 1];           // display tints of the white channels
const WARM_TINT = [1, 0.72, 0.42];
const SEND_MS = 50;                          // at most 20 updates a second while dragging
const DRAG_FADE = 0.25;                      // seconds: the lamp follows a drag closely
const DEMO_SPEEDS = [1, 2, 5, 10, 20, 30, 60, 90, 120, 180, 240, 300, 450, 600];
const OUTER_GAIN = 0.6;                      // the program's outer_peak default

const $ = (s, el = document) => el.querySelector(s);
const $$ = (s, el = document) => [...el.querySelectorAll(s)];
const clamp = (v, lo, hi) => Math.min(hi, Math.max(lo, v));
const lerp = (a, b, t) => a + (b - a) * t;
const toLin = (v) => Math.pow(clamp(v, 0, 1), 2.2);
const toSrgb = (v) => Math.pow(clamp(v, 0, 1), 1 / 2.2);
const hexToRgb = (hex) => {
  const n = parseInt(hex.slice(1), 16);
  return [(n >> 16) & 255, (n >> 8) & 255, n & 255].map((v) => v / 255);
};
const rgbToHex = (rgb) => '#' + rgb.map((v) => Math.round(clamp(v, 0, 1) * 255).toString(16).padStart(2, '0')).join('');
const el = (tag, attrs = {}, ...kids) => {
  const e = document.createElement(tag);
  for (const [k, v] of Object.entries(attrs)) {
    if (k === 'class') e.className = v;
    else if (k.startsWith('on')) e.addEventListener(k.slice(2), v);
    else if (v !== undefined && v !== null) e.setAttribute(k, v);
  }
  e.append(...kids);
  return e;
};

// ---------------------------------------------------------------- colour

// Approximate colour temperature, exactly as color.cct in firmware/programs/prelude.lua.
const CCT = [[1000, [1, 0.06, 0, 0, 0]], [1500, [1, 0.22, 0, 0, 0.25]], [2000, [0.6, 0.12, 0, 0, 1]],
  [2700, [0, 0, 0, 0, 1]], [4000, [0, 0, 0, 0.55, 0.8]], [6500, [0, 0, 0, 1, 0]]];
function cct(k) {
  if (k <= CCT[0][0]) return CCT[0][1].slice();
  if (k >= CCT.at(-1)[0]) return CCT.at(-1)[1].slice();
  for (let i = 0; i < CCT.length - 1; i++) {
    const [k0, a] = CCT[i];
    const [k1, b] = CCT[i + 1];
    if (k <= k1) {
      const t = (1e6 / k - 1e6 / k0) / (1e6 / k1 - 1e6 / k0);
      const c = a.map((v, j) => v + (b[j] - v) * t);
      const m = Math.max(...c);
      return c.map((v) => v / m);
    }
  }
}
const rgb = (hex) => [...hexToRgb(hex).map(toLin), 0, 0];
const OFF = [0, 0, 0, 0, 0];
const scale = (c, k) => c.map((v) => v * k);
const mix = (a, b, t) => a.map((v, i) => v + (b[i] - v) * t);

// Linear display light of five channels.
function light(c) {
  return [0, 1, 2].map((i) => c[i] + c[3] * COOL_TINT[i] + c[4] * WARM_TINT[i]);
}
function cssOf(l, gain = 1) {
  return `rgb(${l.map((v) => Math.round(toSrgb(v * gain) * 255)).join(',')})`;
}
// A colour as a swatch: normalized to its brightest component.
function swatchCss(c) {
  const l = light(c);
  const m = Math.max(...l);
  return m < 1e-5 ? 'var(--off)' : cssOf(l, 1 / m);
}
function hsvLinear(h) {
  h = ((h % 360) + 360) % 360 / 60;
  const i = Math.floor(h);
  const f = h - i;
  return [[1, f, 0], [1 - f, 1, 0], [0, 1, f], [0, 1 - f, 1], [f, 0, 1], [1, 0, 1 - f]][i % 6].concat([0, 0]);
}

// ---------------------------------------------------------------- presets

const WHITES = [
  { k: 1900, name: 'Candle' }, { k: 2400, name: 'Warm' }, { k: 2700, name: 'Soft' },
  { k: 3500, name: 'Neutral' }, { k: 5000, name: 'Daylight' }, { k: 6500, name: 'Cool' },
];
const COLORS = [
  { id: 'red', name: 'Red', hex: '#ff0000' }, { id: 'orange', name: 'Orange', hex: '#ff5a00' },
  { id: 'amber', name: 'Amber', hex: '#ffa000' }, { id: 'green', name: 'Green', hex: '#20ff20' },
  { id: 'teal', name: 'Teal', hex: '#00ffb4' }, { id: 'sky', name: 'Sky', hex: '#30b0ff' },
  { id: 'blue', name: 'Blue', hex: '#1020ff' }, { id: 'violet', name: 'Violet', hex: '#8a20ff' },
  { id: 'pink', name: 'Pink', hex: '#ff2a8a' },
];

// Scenes paint by section (center, middle, edge, outer, back) or by zone.
const SCENES = [
  { id: 'relax', name: 'Relax', brightness: 45, all: cct(2300) },
  { id: 'read', name: 'Read', brightness: 85, all: cct(3500) },
  { id: 'focus', name: 'Focus', brightness: 100, all: cct(5200) },
  { id: 'night', name: 'Night light', brightness: 6,
    sections: { center: cct(1700), middle: scale(cct(1700), 0.5), edge: OFF, outer: OFF, back: scale(cct(1500), 0.6) } },
  { id: 'sunset', name: 'Sunset',
    sections: { center: cct(2000), middle: rgb('#ff7a10'), edge: rgb('#ff3c00'), outer: rgb('#ff1050'), back: rgb('#7020ff') } },
  { id: 'ocean', name: 'Ocean',
    sections: { center: mix(cct(6500), rgb('#30d0ff'), 0.5), middle: rgb('#00e0d0'), edge: rgb('#0090ff'), outer: rgb('#0030ff'), back: rgb('#2010c0') } },
  { id: 'forest', name: 'Forest',
    sections: { center: cct(2700), middle: rgb('#b0ff20'), edge: rgb('#20d020'), outer: rgb('#00a040'), back: rgb('#008070') } },
  { id: 'aurora', name: 'Aurora', effect: 'spin', speed: 12,
    zone: (z) => mix(rgb('#10ff70'), rgb('#9020ff'), 0.5 + 0.5 * Math.sin((z.angle * Math.PI) / 90)) },
  { id: 'fireplace', name: 'Fireplace', effect: 'candle', speed: 45,
    sections: { center: cct(1800), middle: cct(1600), edge: rgb('#ff5200'), outer: rgb('#ff2a00'), back: rgb('#c01000') } },
  { id: 'rainbow', name: 'Rainbow', effect: 'rainbow', speed: 25 },
];

// ---------------------------------------------------------------- state

let layout;
let zones = [];          // zones[id - 1] = {id, chain, index, angle, r0, r1, half, ring, section}
let rings = [];
let sections = [];       // [{key, label, zones}] from the server
let state = null;        // the server's state, with local changes applied
let lamp = {};
let ws = null;
let wsOk = false;
let pending = null;      // changes not yet sent
let pendingFade = null;
let sendTimer = null;
let lastSend = 0;
let demoRequest = false;
const local = {
  get(k, d) { try { const v = localStorage.getItem(`homeapp.${k}`); return v === null ? d : JSON.parse(v); } catch { return d; } },
  set(k, v) { localStorage.setItem(`homeapp.${k}`, JSON.stringify(v)); },
};
let brush = local.get('brush', { hex: '#ff5a00', rgb: 100, cool: 0, warm: 0 });
let tool = 'paint';
let temperature = 2700;

const defaultSections = () => Object.fromEntries(sections.map((s) => [s.key, { on: true, level: 100 }]));
const byId = (id) => zones[id - 1];

function lookPaint(look) {
  if (look.zone) return zones.map((z) => look.zone(z));
  if (look.sections) return zones.map((z) => look.sections[z.section] ?? OFF);
  if (look.all) return zones.map(() => look.all.slice());
  return null;
}

// ---------------------------------------------------------------- sending

// Apply changes locally and send them. Any change to the light takes over
// from the schedule and turns the light on, unless it says otherwise.
function set(changes, fade = state.transition) {
  Object.assign(state, changes);
  pending = Object.assign(pending ?? {}, changes);
  pendingFade = fade;
  if (!sendTimer) sendTimer = setTimeout(flush, Math.max(0, lastSend + SEND_MS - performance.now()));
  render();
}
function take(changes, fade) {
  set({ sunrise_demo: false, override: true, power: true, ...changes }, fade);
}
function flush() {
  sendTimer = null;
  if (!pending || !wsOk) return;
  ws.send(JSON.stringify({ type: 'set', changes: pending, fade: pendingFade }));
  pending = null;
  lastSend = performance.now();
}

function connect(delay = 500) {
  ws = new WebSocket(`${location.protocol === 'https:' ? 'wss' : 'ws'}://${location.host}/ws`);
  ws.onopen = () => { wsOk = true; delay = 500; };
  ws.onmessage = (e) => {
    const m = JSON.parse(e.data);
    if (m.type === 'hello') {
      state = m.state;
      lamp = m.lamp;
      if (!sections.length) {
        sections = m.sections;
        setup();
      }
      if (pending) {                          // offline edits win, then go out
        Object.assign(state, pending);
        flush();
      }
      render();
    } else if (m.type === 'state') {
      Object.assign(state, m.changes, pending ?? {});
      render();
    } else if (m.type === 'lamp') {
      lamp = m.lamp;
      renderLamp();
    } else if (m.type === 'error') {
      toast(m.error);
    }
  };
  ws.onclose = () => {
    wsOk = false;
    renderLamp();
    setTimeout(() => connect(Math.min(delay * 2, 8000)), delay);
  };
}

let toastTimer;
function toast(text) {
  const t = $('#toast');
  t.textContent = text;
  t.hidden = false;
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => { t.hidden = true; }, 4000);
}

// ---------------------------------------------------------------- geometry

function buildZones() {
  for (const band of layout.bands) {
    const c = band.chain;
    const [r0, r1] = c === 0 ? [band.r0, band.r1] : RING_RADII[c];
    band.zones.forEach((index, k) => {
      const id = OFFSET[c] + index + 1;
      const angle = (((band.a0 + band.step * k) % 360) + 360) % 360;
      const ring = c === 0 ? (index >= 26 ? 0 : index >= 18 ? 1 : 2) : c + 2;
      zones[id - 1] = { id, chain: c, index, angle, r0, r1, half: Math.abs(band.step) / 2, ring };
    });
  }
  for (const s of sections) for (const id of s.zones) byId(id).section = s.key;
  // As lua/home/scene.lua: each ring ordered by angle.
  rings = [0, 1, 2, 3, 4].map((r) => zones.filter((z) => z.ring === r).sort((a, b) => a.angle - b.angle));
}

const polar = (r, deg) => [r * Math.cos((deg * Math.PI) / 180), r * Math.sin((deg * Math.PI) / 180)];
function sectorPath(r0, r1, a0, a1) {
  const large = a1 - a0 > 180 ? 1 : 0;
  const f = (p) => p.map((v) => v.toFixed(4)).join(' ');
  if (r0 <= 0) return `M 0 0 L ${f(polar(r1, a0))} A ${r1} ${r1} 0 ${large} 1 ${f(polar(r1, a1))} Z`;
  return `M ${f(polar(r0, a0))} L ${f(polar(r1, a0))} A ${r1} ${r1} 0 ${large} 1 ${f(polar(r1, a1))} ` +
    `L ${f(polar(r0, a1))} A ${r0} ${r0} 0 ${large} 0 ${f(polar(r0, a0))} Z`;
}

// Draws the lamp into an <svg>; returns {zone paths, halo paths} by zone id.
function drawLamp(svg) {
  const NS = 'http://www.w3.org/2000/svg';
  const mk = (tag, attrs) => {
    const e = document.createElementNS(NS, tag);
    for (const [k, v] of Object.entries(attrs)) e.setAttribute(k, v);
    return e;
  };
  svg.replaceChildren();
  const defs = mk('defs', {});
  const blur = mk('filter', { id: 'halo-blur', x: '-50%', y: '-50%', width: '200%', height: '200%' });
  blur.append(mk('feGaussianBlur', { stdDeviation: '0.09' }));
  defs.append(blur);
  svg.append(defs);
  const halos = mk('g', {});
  const body = mk('g', {});
  svg.append(halos, body);
  body.append(mk('circle', { class: 'housing', r: 1.215 }), mk('circle', { class: 'guide', r: 1 }));
  const paths = {};
  const glow = {};
  for (const z of zones) {
    const gap = Math.min(0.8, z.half * 0.05);
    const d = sectorPath(z.r0 + (z.r0 > 0 ? 0.006 : 0), z.r1, z.angle - z.half + gap, z.angle + z.half - gap);
    if (z.chain === 2) {
      const h = mk('path', { d: sectorPath(z.r0 - 0.05, z.r1 + 0.08, z.angle - z.half, z.angle + z.half), class: 'halo' });
      halos.append(h);
      glow[z.id] = h;
    }
    const p = mk('path', { d, class: 'zone', 'data-id': z.id });
    body.append(p);
    paths[z.id] = p;
  }
  return { paths, glow };
}

// ---------------------------------------------------------------- preview

// Zone colours as the lamp gets them: paint times section level.
function zoneColors() {
  return zones.map((z, i) => {
    const s = state.sections[z.section];
    return scale(state.paint[i], s.on ? toLin(s.level / 100) : 0);
  });
}

const flicker = new Float32Array(60).fill(1);
let lastFlicker = 0;

// What the lamp shows at time t (seconds), with the effect simulated the way
// lua/home/manual.lua runs it. Returns {colors, gain}.
function frame(t) {
  let colors = zoneColors();
  let gain = 1;
  const s = state.speed / 100;
  switch (state.effect) {
    case 'breathe': {
      const half = lerp(7, 1.5, s);
      const tri = Math.abs(((t / half) % 2) - 1);      // 1 at full, 0 at the dim end
      gain = lerp(0.12, 1, tri);
      break;
    }
    case 'candle': {
      const tick = lerp(0.25, 0.06, s);
      if (t - lastFlicker > tick) {
        lastFlicker = t;
        for (let i = 0; i < 6; i++) {
          const r = Math.random();
          flicker[Math.floor(Math.random() * 60)] = 1 - 0.5 * r * r;
        }
      }
      for (let i = 0; i < 60; i++) flicker[i] += (1 - flicker[i]) * 0.04;
      colors = colors.map((c, i) => scale(c, flicker[i]));
      break;
    }
    case 'spin': {
      const phase = (t / lerp(40, 4, s)) % 1;
      const out = colors.slice();
      for (const ring of rings) {
        const n = ring.length;
        const pos = phase * n;
        const off = Math.floor(pos);
        const f = pos - off;
        ring.forEach((z, k) => {
          const a = colors[ring[(((k - off) % n) + n) % n].id - 1];
          const b = colors[ring[(((k - off - 1) % n) + n) % n].id - 1];
          out[z.id - 1] = mix(a, b, f);
        });
      }
      colors = out;
      break;
    }
    case 'rainbow': {
      const h0 = ((t / lerp(120, 8, s)) % 1) * 360;
      colors = zones.map((z) => hsvLinear(z.angle + h0));
      break;
    }
    default:
  }
  return { colors, gain };
}

let views = [];
function paintViews(t) {
  if (!state || !views.length) return;
  const { colors, gain } = frame(t);
  const lights = colors.map((c, i) => scale(light(c), zones[i].chain === 1 ? OUTER_GAIN : 1));
  const m = Math.max(1e-6, ...lights.flat());
  for (const v of views) {
    // The preview dims with brightness; the editor shows colours at full strength.
    let g = gain / m;
    if (v.live) g *= state.override ? (state.power ? lerp(0.3, 1, state.brightness / 100) : 0) : 0.55;
    for (const z of zones) {
      const l = lights[z.id - 1];
      const on = Math.max(...l) * g > 0.004;
      const fill = on ? cssOf(l, g) : 'var(--off)';
      v.paths[z.id].setAttribute('fill', fill);
      if (v.glow[z.id]) v.glow[z.id].setAttribute('fill', on ? fill : 'transparent');
    }
  }
}

function animate(now) {
  if (state && state.override && state.power && state.effect !== 'still') paintViews(now / 1000);
  requestAnimationFrame(animate);
}

// ---------------------------------------------------------------- setup

function chip(label, color, onclick, attrs = {}) {
  return el('button', { class: 'chip', type: 'button', 'aria-pressed': 'false', onclick, title: label, ...attrs },
    el('span', { class: 'swatch', style: `background:${color}` }), label);
}

function setup() {
  buildZones();
  const preview = drawLamp($('#preview'));
  const canvas = drawLamp($('#canvas'));
  views = [{ ...preview, live: true }, { ...canvas, live: false }];

  // Header and quick controls.
  $('#override').addEventListener('change', (e) => set({ sunrise_demo: false, override: e.target.checked }));
  $('#sunrise-demo').addEventListener('click', toggleDemo);
  $('#demo-speed').addEventListener('input', e => set({ demo_speed: DEMO_SPEEDS[+e.target.value] }));
  $('#power').addEventListener('click', () => {
    if (state.sunrise_demo) set({ sunrise_demo: false, override: true, power: false });
    else if (!state.override) take({});
    else set({ power: !state.power });
  });
  const brightness = $('#brightness');
  brightness.addEventListener('input', () => take({ brightness: +brightness.value }, DRAG_FADE));

  for (const w of WHITES) {
    $('#whites').append(chip(w.name, swatchCss(cct(w.k)), () => applyTemperature(w.k), { 'data-preset': `temp:${w.k}` }));
  }
  const temp = $('#temperature');
  temp.addEventListener('input', () => applyTemperature(+temp.value, DRAG_FADE));

  for (const c of COLORS) {
    $('#colors').append(chip(c.name, swatchCss(rgb(c.hex)), () => applyLook({ id: `color:${c.id}`, all: rgb(c.hex) }),
      { 'data-preset': `color:${c.id}` }));
  }

  // Detail: tools, brush, sections, effects.
  for (const b of $$('#tools button')) {
    b.addEventListener('click', () => { tool = b.dataset.tool; renderTools(); });
  }
  setupPainting($('#canvas'));
  for (const [id, key] of [['#brush-hex', 'hex'], ['#brush-rgb', 'rgb'], ['#brush-cool', 'cool'], ['#brush-warm', 'warm']]) {
    $(id).addEventListener('input', (e) => {
      brush[key] = key === 'hex' ? e.target.value : +e.target.value;
      local.set('brush', brush);
      renderBrush();
    });
  }
  const brushPresets = [...WHITES.map((w) => ({ name: w.name, c: cct(w.k) })), ...COLORS.map((c) => ({ name: c.name, c: rgb(c.hex) }))];
  for (const p of brushPresets) {
    $('#brush-presets').append(chip(p.name, swatchCss(p.c), () => {
      brush = brushFromChannels(p.c);
      local.set('brush', brush);
      renderBrush();
    }));
  }

  for (const s of sections) {
    const row = el('div', { class: 'section-row', 'data-section': s.key });
    const sw = el('span', { class: 'swatch', role: 'button', tabindex: '0', title: `Fill ${s.label} with the brush` });
    sw.addEventListener('click', () => fillZones(s.zones, state.transition));
    sw.addEventListener('keydown', (e) => { if (e.key === 'Enter' || e.key === ' ') { e.preventDefault(); sw.click(); } });
    const toggle = el('input', { type: 'checkbox', role: 'switch', 'aria-label': `${s.label} on` });
    toggle.addEventListener('change', () => editSection(s.key, { on: toggle.checked }));
    const level = el('input', { type: 'range', min: '0', max: '100', 'aria-label': `${s.label} level` });
    level.addEventListener('input', () => editSection(s.key, { level: +level.value, on: true }, DRAG_FADE));
    row.append(sw, el('span', { class: 'name' }, s.label),
      el('label', { class: 'switch-label' }, toggle, el('span', { class: 'switch small' })),
      el('div', { class: 'level' }, level, el('output')));
    $('#sections').append(row);
  }

  for (const name of ['still', 'breathe', 'candle', 'spin', 'rainbow']) {
    $('#effects').append(el('button', {
      type: 'button', role: 'radio', 'data-effect': name,
      onclick: () => take({ effect: name, preset: null }),
    }, name[0].toUpperCase() + name.slice(1)));
  }
  $('#speed').addEventListener('input', (e) => take({ speed: +e.target.value }, DRAG_FADE));
  $('#transition').addEventListener('input', (e) => set({ transition: +e.target.value / 10 }));

  $('#save-favorite').addEventListener('submit', (e) => {
    e.preventDefault();
    const name = $('#favorite-name').value.trim();
    if (!name) return;
    const scene = { paint: state.paint, sections: state.sections, effect: state.effect, speed: state.speed, brightness: state.brightness };
    const favorites = state.favorites.filter((f) => f.name !== name).concat([{ name, scene: structuredClone(scene) }]);
    set({ favorites, preset: `fav:${name}` }, 0);
    $('#favorite-name').value = '';
    toast(`Saved “${name}”`);
  });

  const detail = $('#detail');
  detail.open = local.get('detailOpen', false);
  detail.addEventListener('toggle', () => local.set('detailOpen', detail.open));
  renderTools();
  renderBrush();
  requestAnimationFrame(animate);
}

// ---------------------------------------------------------------- actions

function applyTemperature(k, fade) {
  temperature = k;
  const exact = WHITES.find((w) => w.k === k);
  applyLook({ id: `temp:${k}`, all: cct(k), name: exact?.name }, fade);
}

// A quick look: paint the whole lamp, reset the sections, keep the current
// brightness unless the look sets one.
function applyLook(look, fade) {
  const changes = { preset: look.id };
  const paint = lookPaint(look);
  if (paint) {
    changes.paint = paint;
    changes.sections = defaultSections();
  }
  if (look.effect) changes.effect = look.effect;
  else if (paint && (state.effect === 'rainbow' || state.effect === 'spin')) changes.effect = 'still';
  if (look.speed !== undefined) changes.speed = look.speed;
  if (look.brightness !== undefined) changes.brightness = look.brightness;
  take(changes, fade);
}

function applyFavorite(f) {
  take({ preset: `fav:${f.name}`, ...structuredClone(f.scene) });
}

function brushChannels(b = brush) {
  const a = toLin(b.rgb / 100);
  const [r, g, bl] = hexToRgb(b.hex).map(toLin);
  return [r * a, g * a, bl * a, toLin(b.cool / 100), toLin(b.warm / 100)];
}
function brushFromChannels(c) {
  const m = Math.max(c[0], c[1], c[2]);
  return {
    hex: m > 0 ? rgbToHex([c[0] / m, c[1] / m, c[2] / m].map(toSrgb)) : brush.hex,
    rgb: Math.round(toSrgb(m) * 100),
    cool: Math.round(toSrgb(c[3]) * 100),
    warm: Math.round(toSrgb(c[4]) * 100),
  };
}

function fillZones(ids, fade = DRAG_FADE) {
  const paint = state.paint.slice();
  const c = brushChannels();
  for (const id of ids) paint[id - 1] = c;
  // Painting a section that's switched off would show nothing: switch it on.
  const secs = structuredClone(state.sections);
  for (const id of ids) secs[byId(id).section].on = true;
  take({ paint, sections: secs, preset: null }, fade);
}

function editSection(key, values, fade) {
  const secs = structuredClone(state.sections);
  Object.assign(secs[key], values);
  take({ sections: secs, preset: null }, fade);
}

function setupPainting(svg) {
  let painting = false;
  const zoneAt = (e) => {
    const t = document.elementFromPoint(e.clientX, e.clientY);
    return t?.dataset?.id && svg.contains(t) ? +t.dataset.id : null;
  };
  const apply = (id) => {
    if (!id) return;
    const z = byId(id);
    if (tool === 'pick') {
      brush = brushFromChannels(state.paint[id - 1]);
      local.set('brush', brush);
      tool = 'paint';
      renderTools();
      renderBrush();
    } else if (tool === 'ring') {
      fillZones(rings[z.ring].map((r) => r.id), state.transition);
    } else {
      const c = brushChannels();
      if (state.paint[id - 1].every((v, i) => Math.abs(v - c[i]) < 1e-6) && state.sections[z.section].on) return;
      fillZones([id]);
    }
  };
  svg.addEventListener('pointerdown', (e) => {
    painting = tool === 'paint';
    apply(zoneAt(e));
    e.preventDefault();
  });
  svg.addEventListener('pointermove', (e) => { if (painting) apply(zoneAt(e)); });
  window.addEventListener('pointerup', () => { painting = false; });
  window.addEventListener('pointercancel', () => { painting = false; });
}

// ---------------------------------------------------------------- rendering

const EFFECT_NAMES = { still: '', breathe: 'breathing', candle: 'flickering', spin: 'turning', rainbow: 'rainbow' };

function presetName(id) {
  if (!id) return 'Custom';
  const [kind, rest] = id.split(':');
  if (kind === 'temp') return WHITES.find((w) => `${w.k}` === rest)?.name ?? `${rest} K`;
  if (kind === 'color') return COLORS.find((c) => c.id === rest)?.name ?? 'Colour';
  if (kind === 'scene') return SCENES.find((s) => s.id === rest)?.name ?? 'Scene';
  if (kind === 'fav') return rest;
  return 'Custom';
}

function setRange(input, value) {
  if (document.activeElement !== input || !input.matches(':active')) input.value = value;
}

function render() {
  if (!state || !zones.length) return;
  const { override, power, brightness, effect } = state;
  $('#override').checked = override || state.sunrise_demo;
  let line = 'Following the sunrise schedule';
  if (override) {
    line = power ? `${presetName(state.preset)} · ${Math.round(brightness)}%` : 'Off';
    if (power && EFFECT_NAMES[effect]) line += ` · ${EFFECT_NAMES[effect]}`;
  }
  if (state.sunrise_demo) line = 'Sunrise demo';
  $('#mode-line').textContent = line;
  $('#quick').classList.toggle('following', !override || state.sunrise_demo);
  $('#preview').style.display = state.sunrise_demo ? 'none' : '';
  $('#hero-note').textContent = state.sunrise_demo ? 'The sunrise demo controls the lamp.' : override ? '' : 'The schedule is in charge. Touch any control to take over.';

  $('#power').setAttribute('aria-pressed', String(override && power));
  setRange($('#brightness'), brightness);
  $('#brightness-value').textContent = `${Math.round(brightness)}%`;
  const preset = state.preset ?? '';
  if (preset.startsWith('temp:')) temperature = +preset.slice(5);
  setRange($('#temperature'), temperature);
  $('#temperature-value').textContent = `${temperature} K`;
  for (const b of $$('[data-preset]')) b.setAttribute('aria-pressed', String(override && b.dataset.preset === preset));

  renderScenes();
  renderDetail();
  paintViews(performance.now() / 1000);
  renderLamp();
}

function sceneBackground(look) {
  if (look.id === 'rainbow') return 'conic-gradient(red, yellow, lime, cyan, blue, magenta, red)';
  const paint = look.paint ?? lookPaint(look);
  const pick = [27, 22, 10, 38, 54].map((id) => swatchCss(paint[id - 1]));
  if (look.brightness !== undefined && look.brightness < 15) {
    return `radial-gradient(circle at 50% 40%, ${pick[0]}, #1a120c 75%)`;
  }
  return `radial-gradient(circle at 30% 35%, ${pick[0]}, transparent 60%), linear-gradient(135deg, ${pick.slice(1).join(', ')})`;
}

let shownFavorites = null;
function renderScenes() {
  if (state.favorites !== shownFavorites) {          // replaced, never edited in place
    shownFavorites = state.favorites;
    const tiles = $('#scenes');
    tiles.replaceChildren();
    for (const s of SCENES) {
      tiles.append(el('button', {
        class: 'tile', type: 'button', 'data-preset': `scene:${s.id}`, style: `background:${sceneBackground(s)}`,
        onclick: () => applyLook({ ...s, id: `scene:${s.id}` }),
      }, el('span', {}, s.name)));
    }
    for (const f of state.favorites) {
      tiles.append(el('button', {
        class: 'tile', type: 'button', 'data-preset': `fav:${f.name}`,
        style: `background:${sceneBackground({ paint: favPaint(f), brightness: f.scene.brightness })}`,
        onclick: () => applyFavorite(f),
      }, el('span', { class: 'fav', 'aria-hidden': 'true' }, '★'), el('span', {}, f.name)));
    }
    const list = $('#favorite-list');
    list.replaceChildren();
    for (const f of state.favorites) {
      list.append(el('li', {},
        el('span', { class: 'swatch', style: `background:${sceneBackground({ paint: favPaint(f) })}` }),
        el('span', {}, f.name),
        el('button', { type: 'button', onclick: () => applyFavorite(f) }, 'Apply'),
        el('button', {
          type: 'button',
          onclick: () => set({ favorites: state.favorites.filter((x) => x !== f) }, 0),
        }, 'Delete')));
    }
    if (!state.favorites.length) list.append(el('li', { class: 'hint' }, 'Saved looks appear here and with the scenes.'));
  }
  const preset = state.preset ?? '';
  for (const b of $$('#scenes [data-preset]')) b.setAttribute('aria-pressed', String(state.override && b.dataset.preset === preset));
}

function favPaint(f) {
  return f.scene.paint.map((c, i) => {
    const s = f.scene.sections[zones[i].section];
    return scale(c, s.on ? toLin(s.level / 100) : 0);
  });
}

function renderDetail() {
  for (const s of sections) {
    const row = $(`[data-section="${s.key}"]`);
    const sec = state.sections[s.key];
    const avg = [0, 1, 2, 3, 4].map((i) => s.zones.reduce((a, id) => a + state.paint[id - 1][i], 0) / s.zones.length);
    $('.swatch', row).style.background = swatchCss(avg);
    $('input[type=checkbox]', row).checked = sec.on;
    setRange($('input[type=range]', row), sec.level);
    $('output', row).textContent = `${Math.round(sec.level)}%`;
    row.classList.toggle('off', !sec.on);
  }
  for (const b of $$('#effects button')) b.setAttribute('aria-checked', String(b.dataset.effect === state.effect));
  setRange($('#speed'), state.speed);
  $('#speed').nextElementSibling.textContent = `${Math.round(state.speed)}%`;
  setRange($('#transition'), Math.round(state.transition * 10));
  $('#transition').nextElementSibling.textContent = `${state.transition.toFixed(1)} s`;
}

const TOOL_HINTS = {
  paint: 'Drag across zones to paint them with the brush.',
  ring: 'Tap a zone to fill its whole ring with the brush.',
  pick: 'Tap a zone to load its colour into the brush.',
};
function renderTools() {
  for (const b of $$('#tools button')) b.setAttribute('aria-checked', String(b.dataset.tool === tool));
  $('#tool-hint').textContent = TOOL_HINTS[tool];
}

function renderBrush() {
  $('#brush-hex').value = brush.hex;
  for (const [id, key] of [['#brush-rgb', 'rgb'], ['#brush-cool', 'cool'], ['#brush-warm', 'warm']]) {
    $(id).value = brush[key];
    $(id).nextElementSibling.textContent = `${brush[key]}%`;
  }
  $('#brush-swatch').style.background = swatchCss(brushChannels());
}

// An explicit demo request gets an HTTP response, while the lamp status
// confirms when its mailbox has actually been set.
async function toggleDemo() {
  demoRequest = true;
  renderDemo();
  try {
    const response = await fetch('/api/set', {
      method: 'POST', headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ changes: { sunrise_demo: !state.sunrise_demo, demo_speed: state.demo_speed } }),
    });
    const result = await response.json();
    if (!response.ok) throw new Error(result.error || 'Could not change demo');
    state.sunrise_demo = result.state.sunrise_demo;
    render();
  } catch (error) {
    toast(error.message);
  } finally {
    demoRequest = false;
    renderDemo();
  }
}

function renderDemo() {
  const button = $('#sunrise-demo');
  const status = $('#demo-status');
  const wanted = !!state?.sunrise_demo;
  const active = !!lamp.sunrise_demo_active;
  const ready = wsOk && lamp.online && lamp.compatible && lamp.sunrise_demo_supported;
  button.disabled = !ready || demoRequest;
  button.textContent = wanted ? 'Stop sunrise demo' : 'Start sunrise demo';
  const slider = $('#demo-speed');
  const speed = state?.demo_speed ?? 120;
  const index = DEMO_SPEEDS.reduce((best, value, i) => Math.abs(value - speed) < Math.abs(DEMO_SPEEDS[best] - speed) ? i : best, 0);
  setRange(slider, index);
  slider.setAttribute('aria-valuetext', `${speed} times real sunrise speed`);
  $('#demo-speed-value').textContent = `${speed}×`;
  button.setAttribute('aria-pressed', String(active));
  let message;
  if (!wsOk || !lamp.online) message = 'Waiting for the lamp connection…';
  else if (!lamp.sunrise_demo_supported) message = 'The lamp needs the updated home program.';
  else if (demoRequest || wanted !== active) message = wanted ? 'Starting sunrise on the lamp…' : 'Sending command to the lamp…';
  else if (active) {
    message = `Sunrise demo enabled on lamp · ${speed}× speed`;
  } else message = 'Replay the next scheduled sunrise at the selected speed.';
  if (status.textContent !== message) status.textContent = message;
}

function renderLamp() {
  renderDemo();
  const dot = $('#link-dot');
  const banner = $('#banner');
  let problem = null;
  if (!wsOk) problem = 'Reconnecting to the lamp server…';
  else if (!lamp.online) problem = `The lamp isn't reachable (${lamp.message}). Changes will be sent when it's back.`;
  else if (!lamp.compatible) problem = lamp.message;
  dot.className = `dot ${!wsOk || !lamp.online || !lamp.compatible ? 'bad' : 'ok'}`;
  banner.hidden = !problem;
  if (problem) banner.textContent = problem;

  const rows = [];
  const add = (k, v) => { if (v !== undefined && v !== null && v !== '') rows.push([k, v]); };
  add('Name', lamp.name);
  add('Connection', lamp.online ? 'connected' : lamp.message);
  add('Program', lamp.program && `${lamp.program}${lamp.builtin ? ' (built-in)' : ''}: ${lamp.program_state}`);
  add('Program error', lamp.program_error);
  add('Phase', lamp.phase);
  add('Wi-Fi', lamp.wifi && `${lamp.wifi}${lamp.rssi ? `, ${lamp.rssi} dBm` : ''}`);
  add('Firmware', lamp.fw);
  if (typeof lamp.max_level === 'number') add('Output cap', `${Math.round(lamp.max_level * 1000) / 10}%`);
  if (typeof lamp.power_scale === 'number' && lamp.power_scale < 0.999) add('Power limiter', `×${lamp.power_scale.toFixed(2)}`);
  if (lamp.seen) add('Last update', new Date(lamp.seen * 1000).toLocaleTimeString());
  $('#lamp-info').replaceChildren(...rows.flatMap(([k, v]) => [el('dt', {}, k), el('dd', {}, String(v))]));
  $('#lamp-hint').textContent = typeof lamp.max_level === 'number' && lamp.max_level < 0.25
    ? `The lamp caps its output at ${Math.round(lamp.max_level * 1000) / 10}% of full power (the max_level setting), so 100% here is still dim. An admin can raise it with tools/h12d0 settings max_level=1.`
    : '';
}

// ---------------------------------------------------------------- start

fetch('/layout.json').then((r) => r.json()).then((l) => {
  layout = l;
  connect();
  setInterval(renderDemo, 500);
});
