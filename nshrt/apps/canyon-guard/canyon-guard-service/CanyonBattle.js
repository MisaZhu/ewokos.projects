// Ported from WebOS ar/canyon-guard-widget/canyon-guard-widget.ar.js.
// The original scene owns geometry, combat and animation. NSH owns input, HUD,
// timing and rendering. Shader IDs below select CPU equivalents (sokol_scene.h).
import { THREE } from "../../shared/three_sokol";
const TAU = Math.PI * 2;
const clamp = (v, a, b) => (v < a ? a : v > b ? b : v);
const lerp = (a, b, t) => a + (b - a) * t;
const smooth = (e0, e1, x) => {
  const t = clamp((x - e0) / (e1 - e0), 0, 1);
  return t * t * (3 - 2 * t);
};
const easeOutCubic = (t) => 1 - Math.pow(1 - clamp(t, 0, 1), 3);
const easeOutBack = (t) => {
  const c = 1.9;
  const u = clamp(t, 0, 1) - 1;
  return 1 + (c + 1) * u * u * u + c * u * u;
};
const rand = (a, b) => a + Math.random() * (b - a);
const angleTo = (from, to) => {
  let d = (to - from) % TAU;
  if (d > Math.PI) d -= TAU;
  if (d < -Math.PI) d += TAU;
  return d;
};

let seed = 20261208;
const srand = () => {
  seed = (seed + 0x6d2b79f5) | 0;
  let t = Math.imul(seed ^ (seed >>> 15), 1 | seed);
  t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t;
  return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
};
const sr = (a, b) => a + srand() * (b - a);

function hash2(i, j) {
  let h = (Math.imul(i, 374761393) + Math.imul(j, 668265263)) | 0;
  h = Math.imul(h ^ (h >>> 13), 1274126177);
  h ^= h >>> 16;
  return (h >>> 0) / 4294967295;
}
function noise2(x, y) {
  const xi = Math.floor(x);
  const yi = Math.floor(y);
  let fx = x - xi;
  let fy = y - yi;
  fx = fx * fx * (3 - 2 * fx);
  fy = fy * fy * (3 - 2 * fy);
  const ix0 = Math.imul(xi, 374761393);
  const ix1 = Math.imul(xi + 1, 374761393);
  const iy0 = Math.imul(yi, 668265263);
  const iy1 = Math.imul(yi + 1, 668265263);
  let ha = (ix0 + iy0) | 0; ha = Math.imul(ha ^ (ha >>> 13), 1274126177); ha = ((ha ^ (ha >>> 16)) >>> 0) / 4294967295;
  let hb = (ix1 + iy0) | 0; hb = Math.imul(hb ^ (hb >>> 13), 1274126177); hb = ((hb ^ (hb >>> 16)) >>> 0) / 4294967295;
  let hc = (ix0 + iy1) | 0; hc = Math.imul(hc ^ (hc >>> 13), 1274126177); hc = ((hc ^ (hc >>> 16)) >>> 0) / 4294967295;
  let hd = (ix1 + iy1) | 0; hd = Math.imul(hd ^ (hd >>> 13), 1274126177); hd = ((hd ^ (hd >>> 16)) >>> 0) / 4294967295;
  const ab = ha + (hb - ha) * fx;
  const cd = hc + (hd - hc) * fx;
  return ab + (cd - ab) * fy;
}
function fbm(x, y) {
  const s =
    noise2(x, y) * 0.5 +
    noise2(x * 2.03, y * 2.03) * 0.25 +
    noise2(x * 4.1209, y * 4.1209) * 0.125 +
    noise2(x * 8.365427, y * 8.365427) * 0.0625;
  return s / 0.9375;
}
// ───────────────────────────── palette & layout ─────────────────────────────
const C = {
  grassA: 0x3d8a3c,
  grassB: 0x8ccc4e,
  dry: 0xc8bf62,
  dirt: 0x8a6a45,
  sand: 0xd9c393,
  waterBed: 0x2a86b0,
  soil: 0x6b4a32,
  stone: 0xeee7d8,
  stoneDark: 0x9c9486,
  slate: 0x4a5a78,
  wood: 0x9a6a40,
  woodDark: 0x5e3c22,
  iron: 0x2c3850,
  gold: 0xf5c45a,
  cream: 0xf6efe0,
  roof: 0x3a6fd8,
  roofDark: 0x2a4fa8,
  amber: 0xffc857,
  teal: 0x4fc3ff,
  coral: 0xff7a3d,
  rose: 0xff3d55,
  violet: 0xb070ff,
  warm: 0xffe2a6,
  red: 0xc8323e,
  redDark: 0x4a1a26,
  blue: 0x2f6fe0,
};
const TOP = 0.72;
const R_TOP = 1.12;
const TIP_Y = 0.1;
const PATH_W = 0.13;
const PATH_PTS = [
  [-0.96, -0.16],
  [-0.7, -0.38],
  [-0.36, -0.58],
  [-0.02, -0.5],
  [0.1, -0.2],
  [-0.12, 0.08],
  [-0.46, 0.22],
  [-0.58, 0.52],
  [-0.3, 0.76],
  [0.08, 0.7],
  [0.36, 0.48],
  [0.44, 0.12],
  [0.6, -0.14],
  [0.7, 0.06],
];
const PAD_PTS = [
  [-0.66, -0.06],
  [-0.3, -0.26],
  [0.32, -0.4],
  [-0.24, 0.42],
  [0.12, 0.3],
  [0.62, 0.6],
  [-0.84, 0.3],
  [-0.6, -0.72],
  [0.1, -0.82],
  [0.02, 0.98],
  [0.86, -0.4],
  [0.27, -0.02],
];
const POOL = { x: 0.48, z: -0.8, r: 0.1 };

export const TOWERS = {
  ballista: {
    name: "箭塔",
    en: "ARROW",
    cost: 90,
    up: [110, 170],
    color: C.amber,
    air: true,
    dmg: [22, 34, 52],
    rate: [0.85, 0.72, 0.6],
    range: [0.44, 0.48, 0.53],
    desc: "单体速射 · 可对空",
  },
  prism: {
    name: "法塔",
    en: "ARCANE",
    cost: 130,
    up: [150, 230],
    color: C.teal,
    air: true,
    dmg: [15, 23, 35],
    rate: [1.05, 0.94, 0.8],
    range: [0.4, 0.44, 0.48],
    pierce: [3, 4, 6],
    desc: "法术穿透 · 可对空",
  },
  ember: {
    name: "炮塔",
    en: "CANNON",
    cost: 150,
    up: [170, 260],
    color: C.coral,
    air: false,
    dmg: [30, 46, 70],
    rate: [1.6, 1.42, 1.22],
    range: [0.38, 0.42, 0.46],
    splash: [0.13, 0.15, 0.18],
    burn: [6, 10, 16],
    desc: "范围轰击 · 仅对地",
  },
};
const ENEMIES = {
  grub: { name: "近战兵", hp: 46, speed: 0.15, gold: 7, armor: 0, scale: 1.3, c: 0.058, bar: 0.13 },
  runner: { name: "刺客兵", hp: 30, speed: 0.27, gold: 6, armor: 0, scale: 1.3, c: 0.05, bar: 0.115 },
  bulwark: { name: "炮车", hp: 170, speed: 0.095, gold: 18, armor: 5, scale: 1.5, c: 0.08, bar: 0.18 },
  wisp: { name: "灵蝠", hp: 40, speed: 0.19, gold: 9, armor: 0, fly: true, scale: 1.5, c: 0, bar: 0.06 },
  colossus: {
    name: "暴君",
    hp: 2600,
    speed: 0.075,
    gold: 220,
    armor: 8,
    boss: true,
    scale: 2.5,
    c: 0.17,
    bar: 0.4,
  },
};
const W = (k, n, gap, at = 0) => ({ k, n, gap, at });
export const WAVES = [
  { name: "先锋", sub: "敌方兵线抵达", g: [W("grub", 8, 1.1)] },
  { name: "疾袭", sub: "刺客兵来袭，速度极快", g: [W("grub", 7, 1.0), W("runner", 5, 0.7, 3)] },
  { name: "攻城", sub: "炮车护甲坚厚，轻伤难破", g: [W("runner", 9, 0.6), W("bulwark", 2, 3.2, 2)] },
  { name: "夜袭", sub: "灵蝠飞行 · 炮塔无法命中", g: [W("grub", 10, 0.75), W("wisp", 6, 1.0, 2)] },
  {
    name: "三路合围",
    sub: "兵线、炮车与灵蝠齐至",
    g: [W("bulwark", 4, 2.4), W("runner", 10, 0.55, 1), W("wisp", 4, 1.1, 4)],
  },
  {
    name: "兵临城下",
    sub: "敌军攻势渐强",
    g: [W("grub", 14, 0.6), W("wisp", 6, 0.9, 3), W("bulwark", 4, 2.2, 5)],
  },
  { name: "狂潮", sub: "刺客与炮车交替冲锋", g: [W("runner", 16, 0.45), W("bulwark", 6, 1.8, 2)] },
  { name: "遮天", sub: "灵蝠蔽日", g: [W("wisp", 12, 0.6), W("grub", 10, 0.6, 2), W("bulwark", 5, 2.0, 4)] },
  {
    name: "决战前夕",
    sub: "最后的兵潮",
    g: [W("bulwark", 7, 1.6), W("runner", 16, 0.42, 1), W("wisp", 10, 0.7, 3)],
  },
  {
    name: "暴君降临",
    sub: "守护水晶！",
    g: [W("colossus", 1, 1, 2), W("grub", 12, 0.7), W("runner", 10, 0.6, 6)],
  },
];
const hpScale = (w) => 1 + 0.13 * (w - 1) + 0.012 * (w - 1) * (w - 1);

export function createBattle(notify) {
  seed = 20261208;
  const track = (obj) => obj;
  const noRaycast = () => {};
  const banner = (_, title, sub) => notify(`${title} · ${sub}`);
  const toast = notify,
    announce = notify;
  const label = (text, x, y, z, hex) => {
    // Small in-world feedback on platforms without a text texture atlas.
    burst(x, y, z, hex, 4, 0.07, 0.012, 0.4, 0.05);
  };
  // ───────────────────────────── helpers ─────────────────────────────
  const _m4 = new THREE.Matrix4();
  const _q = new THREE.Quaternion();
  const _e = new THREE.Euler();
  const _p = new THREE.Vector3();
  const _s = new THREE.Vector3();
  const _v1 = new THREE.Vector3();
  const _v2 = new THREE.Vector3();
  const _v3 = new THREE.Vector3();
  const _c = new THREE.Color();
  const _hexCache = new Map();
  function hexColor(hex) {
    let c = _hexCache.get(hex);
    if (!c) {
      c = new THREE.Color(hex);
      _hexCache.set(hex, c);
    }
    return c;
  }
  const Y_AXIS = new THREE.Vector3(0, 1, 0);
  const Z_AXIS = new THREE.Vector3(0, 0, 1);

  function mtx(p = [0, 0, 0], r = [0, 0, 0], s = 1) {
    _e.set(r[0], r[1], r[2]);
    _q.setFromEuler(_e);
    _p.set(p[0], p[1], p[2]);
    if (typeof s === "number") _s.set(s, s, s);
    else _s.set(s[0], s[1], s[2]);
    return new THREE.Matrix4().compose(_p, _q, _s);
  }
  const P = (geo, color, p, r, s) => ({ geo, color, m: mtx(p, r, s) });

  /** Merge parts into one vertex-coloured geometry; `jitter` varies brightness per triangle (faceted look). */
  const _nrmMat3 = new THREE.Matrix3();
  function mergeParts(parts, jitter = 0.08) {
    let total = 0;
    for (let p = 0; p < parts.length; p += 1) {
      const g = parts[p].geo;
      total += g.index ? g.index.count : g.attributes.position.count;
    }
    const pos = new Float32Array(total * 3);
    const nor = new Float32Array(total * 3);
    const col = new Float32Array(total * 3);
    let o = 0;
    for (let p = 0; p < parts.length; p += 1) {
      const pt = parts[p];
      const g = pt.geo;
      const pArr = g.attributes.position.array;
      const nAttr = g.attributes.normal;
      const nArr = nAttr ? nAttr.array : null;
      const idxAttr = g.index;
      const idxArr = idxAttr ? idxAttr.array : null;
      const vc = idxAttr ? idxAttr.count : g.attributes.position.count;
      const me = pt.m.elements;
      const m0 = me[0], m1 = me[1], m2 = me[2];
      const m4 = me[4], m5 = me[5], m6 = me[6];
      const m8 = me[8], m9 = me[9], m10 = me[10];
      const m12 = me[12], m13 = me[13], m14 = me[14];
      _nrmMat3.getNormalMatrix(pt.m);
      const ne = _nrmMat3.elements;
      const n0 = ne[0], n1 = ne[1], n2 = ne[2];
      const n3 = ne[3], n4 = ne[4], n5 = ne[5];
      const n6 = ne[6], n7 = ne[7], n8 = ne[8];
      const hc = hexColor(pt.color);
      const cr = hc.r, cg = hc.g, cb = hc.b;
      let k = 1;
      for (let i = 0; i < vc; i += 1) {
        if (i % 3 === 0) k = 1 + (Math.random() - 0.5) * jitter;
        const vi = (idxArr ? idxArr[i] : i) * 3;
        const j = (o + i) * 3;
        const px = pArr[vi], py = pArr[vi + 1], pz = pArr[vi + 2];
        pos[j]     = m0 * px + m4 * py + m8 * pz + m12;
        pos[j + 1] = m1 * px + m5 * py + m9 * pz + m13;
        pos[j + 2] = m2 * px + m6 * py + m10 * pz + m14;
        if (nArr) {
          const nx = nArr[vi], ny = nArr[vi + 1], nz = nArr[vi + 2];
          const tx = n0 * nx + n3 * ny + n6 * nz;
          const ty = n1 * nx + n4 * ny + n7 * nz;
          const tz = n2 * nx + n5 * ny + n8 * nz;
          const inv = 1 / (Math.hypot(tx, ty, tz) || 1);
          nor[j] = tx * inv; nor[j + 1] = ty * inv; nor[j + 2] = tz * inv;
        } else {
          nor[j + 1] = 1;
        }
        col[j] = cr * k;
        col[j + 1] = cg * k;
        col[j + 2] = cb * k;
      }
      o += vc;
      g.dispose();
    }
    const out = new THREE.BufferGeometry();
    out.setAttribute("position", new THREE.BufferAttribute(pos, 3));
    out.setAttribute("normal", new THREE.BufferAttribute(nor, 3));
    out.setAttribute("color", new THREE.BufferAttribute(col, 3));
    out.computeBoundingSphere();
    return track(out);
  }

  const GEO = new Map();
  const geo = (key, make) => {
    if (!GEO.has(key)) GEO.set(key, track(make()));
    return GEO.get(key);
  };

  const windify = (mat, amplitude) => {
    mat.userData.wind = amplitude;
    return mat;
  };
  const FX = { k: 0.65 };
  const std = (color, o = {}) =>
    track(
      o.pbr
        ? new THREE.MeshStandardMaterial({
            color,
            roughness: o.rough ?? 0.7,
            metalness: o.metal ?? 0.05,
            emissive: new THREE.Color(o.emissive ?? 0x000000),
            emissiveIntensity: o.ei ?? 1,
            flatShading: !!o.flat,
            vertexColors: !!o.vc,
            transparent: !!o.transparent,
            opacity: o.opacity ?? 1,
          })
        : new THREE.MeshLambertMaterial({
            color,
            emissive: new THREE.Color(o.emissive ?? 0x000000),
            emissiveIntensity: o.ei ?? 1,
            flatShading: !!o.flat,
            vertexColors: !!o.vc,
            transparent: !!o.transparent,
            opacity: o.opacity ?? 1,
          }),
    );
  const basic = (color, o = {}) =>
    track(
      new THREE.MeshBasicMaterial({
        color,
        transparent: !!o.transparent,
        opacity: o.opacity ?? 1,
        depthWrite: o.depthWrite ?? true,
        blending: o.additive ? THREE.AdditiveBlending : THREE.NormalBlending,
        side: o.side ?? THREE.FrontSide,
        vertexColors: !!o.vc,
        toneMapped: o.toneMapped ?? true,
      }),
    );

  const M = {
    vc: std(0xffffff, { vc: true, rough: 0.78 }),
    vcFlat: std(0xffffff, { vc: true, rough: 0.86, flat: true }),
    gold: std(C.gold, { pbr: true, metal: 0.85, rough: 0.3 }),
    iron: std(C.iron),
    teal: std(0xbfe8ff, { emissive: 0x2a8cff, ei: 1.3, flat: true }),
    rose: std(0xffa0aa, { emissive: 0xff2a44, ei: 1.3, flat: true }),
    violet: std(0xe0c8ff, { emissive: 0x8a4cff, ei: 1.2, flat: true }),
    molten: std(0xffa060, { emissive: 0xff5a1f, ei: 2.4, rough: 0.5 }),
    window: basic(0xffc779),
    eye: basic(0xfff1b8),
    eyeRed: basic(0xff7a3a),
    hidden: track(new THREE.MeshBasicMaterial({ visible: false })),
  };
  const glowMats = {};
  const glowMat = (hex) => glowMats[hex] || (glowMats[hex] = basic(hex));

  const shaderMat = (shade, uniforms = {}, options = {}) => {
    const mat = basic(0xffffff, { ...options, transparent: true, depthWrite: false });
    mat.uniforms = uniforms;
    mat.userData.sokolShade = shade;
    return mat;
  };
  const col3 = (hex) => ({ value: new THREE.Color(hex) });
  const GLOW_TEX = null;
  function glowSprite(hex, size, opacity = 1) {
    const s = new THREE.Sprite(
      track(
        new THREE.SpriteMaterial({
          map: GLOW_TEX,
          color: hex,
          transparent: true,
          opacity,
          depthWrite: false,
          blending: THREE.AdditiveBlending,
        }),
      ),
    );
    s.scale.set(size, size, 1);
    s.raycast = noRaycast;
    return s;
  }

  // ───────────────────────────── scene graph ─────────────────────────────
  const root = new THREE.Group();
  root.name = "canyon-guard";
  const world = new THREE.Group();
  root.add(world);
  const fxRoot = new THREE.Group();
  world.add(fxRoot);

  const sun = new THREE.DirectionalLight(0xfff1da, 2.05);
  sun.position.set(-1.6, 2.6, 1.3);
  sun.castShadow = true;
  sun.shadow.mapSize.set(1536, 1536);
  sun.shadow.bias = -0.0004;
  sun.target.position.set(0, TOP, 0);
  const hemi = new THREE.HemisphereLight(0xaad0ff, 0x5c4636, 0.52);
  root.add(sun, sun.target, hemi);

  const shadowCatcher = new THREE.Mesh(
    geo("catcher", () => new THREE.PlaneGeometry(3.4, 3.4).rotateX(-Math.PI / 2)),
    track(new THREE.ShadowMaterial({ opacity: 0.36, depthWrite: false })),
  );
  shadowCatcher.position.y = 0.002;
  shadowCatcher.receiveShadow = true;
  shadowCatcher.raycast = noRaycast;
  root.add(shadowCatcher);

  // ───────────────────────────── path ─────────────────────────────
  const curve = new THREE.CatmullRomCurve3(
    PATH_PTS.map(([x, z]) => new THREE.Vector3(x, 0, z)),
    false,
    "centripetal",
    0.5,
  );
  const pathLen = curve.getLength();
  const LUT_N = 640;
  const lut = curve.getSpacedPoints(LUT_N);
  const lutT = lut.map((p, i) => {
    const a = lut[Math.max(0, i - 1)];
    const b = lut[Math.min(LUT_N, i + 1)];
    return new THREE.Vector3(b.x - a.x, 0, b.z - a.z).normalize();
  });
  function samplePath(d, out) {
    const u = clamp(d / pathLen, 0, 1) * LUT_N;
    const i = Math.min(LUT_N - 1, Math.floor(u));
    const f = u - i;
    const a = lut[i];
    const b = lut[i + 1];
    out.x = lerp(a.x, b.x, f);
    out.z = lerp(a.z, b.z, f);
    const t = lutT[i];
    out.tx = t.x;
    out.tz = t.z;
    return out;
  }
  const lutX = new Float32Array(LUT_N + 1);
  const lutZ = new Float32Array(LUT_N + 1);
  for (let i = 0; i <= LUT_N; i += 1) {
    lutX[i] = lut[i].x;
    lutZ[i] = lut[i].z;
  }
  const CHUNK_SZ = 16;
  const CHUNK_N = Math.ceil((LUT_N + 1) / CHUNK_SZ);
  const chunkCx = new Float32Array(CHUNK_N);
  const chunkCz = new Float32Array(CHUNK_N);
  const chunkR = new Float32Array(CHUNK_N);
  for (let c = 0; c < CHUNK_N; c += 1) {
    const i0 = c * CHUNK_SZ;
    const i1 = Math.min(LUT_N, i0 + CHUNK_SZ - 1);
    const mid = (i0 + i1) >> 1;
    const cx = lutX[mid], cz = lutZ[mid];
    chunkCx[c] = cx;
    chunkCz[c] = cz;
    let maxD2 = 0;
    for (let i = i0; i <= i1; i += 1) {
      const dx = lutX[i] - cx, dz = lutZ[i] - cz;
      const d2 = dx * dx + dz * dz;
      if (d2 > maxD2) maxD2 = d2;
    }
    chunkR[c] = Math.sqrt(maxD2);
  }
  function nearestPath(x, z) {
    // Exact two-stage bounding-sphere search over the 641-point path LUT.
    let best = 1e9;
    for (let c = 0; c < CHUNK_N; c += 1) {
      const dx = chunkCx[c] - x, dz = chunkCz[c] - z;
      const d = dx * dx + dz * dz;
      if (d < best) best = d;
    }
    let bestR = Math.sqrt(best);
    for (let c = 0; c < CHUNK_N; c += 1) {
      const dx = chunkCx[c] - x, dz = chunkCz[c] - z;
      const lim = bestR + chunkR[c];
      if (dx * dx + dz * dz > lim * lim) continue;
      const i0 = c * CHUNK_SZ;
      const i1 = i0 + CHUNK_SZ - 1 <= LUT_N ? i0 + CHUNK_SZ - 1 : LUT_N;
      for (let i = i0; i <= i1; i += 1) {
        const px = lutX[i] - x, pz = lutZ[i] - z;
        const d = px * px + pz * pz;
        if (d < best) {
          best = d;
          bestR = Math.sqrt(best);
        }
      }
    }
    return bestR;
  }
  const pathEnd = lut[LUT_N];
  const endT = lutT[LUT_N];
  const BASTION = { x: pathEnd.x + endT.x * 0.17, z: pathEnd.z + endT.z * 0.17 };
  const startT = lutT[0];
  const PORTAL = { x: lut[0].x - startT.x * 0.04, z: lut[0].z - startT.z * 0.04 };

  const rimAngle = Math.atan2(POOL.z, POOL.x);
  const FLATS = [
    ...PAD_PTS.map(([x, z]) => ({ x, z, r: 0.1 })),
    { x: BASTION.x, z: BASTION.z, r: 0.25 },
    { x: PORTAL.x, z: PORTAL.z, r: 0.15 },
  ];
  function segDist(px, pz, ax, az, bx, bz) {
    const vx = bx - ax;
    const vz = bz - az;
    const t = clamp(((px - ax) * vx + (pz - az) * vz) / (vx * vx + vz * vz), 0, 1);
    return Math.hypot(px - (ax + vx * t), pz - (az + vz * t));
  }
  const edgeR = (theta) =>
    R_TOP * (1 + 0.028 * (noise2(Math.cos(theta) * 2.6 + 5, Math.sin(theta) * 2.6 + 5) - 0.5) * 2);
  const STREAM = {
    ax: POOL.x,
    az: POOL.z,
    bx: Math.cos(rimAngle) * (edgeR(rimAngle) - 0.01),
    bz: Math.sin(rimAngle) * (edgeR(rimAngle) - 0.01),
  };

  // Pre-convert constant terrain colors once (avoids 200k+ sRGB pow() calls in QuickJS).
  const _colA = new THREE.Color(C.grassA);
  const _colB = new THREE.Color(C.grassB);
  const _colDry = new THREE.Color(C.dry);
  const _colDirt = new THREE.Color(C.dirt);
  const _colSand = new THREE.Color(C.sand);
  const _colBed = new THREE.Color(C.waterBed);
  const _colSoil = new THREE.Color(C.soil);
  const _colCliffDeep = new THREE.Color(0x3d3052);
  const _colTip = new THREE.Color(0x2c2440);
  const _tCol = { r: 0, g: 0, b: 0 };
  const _tOut = { y: 0, col: _tCol, pathK: 0, waterK: 0, flat: 0, rimK: 0, n: 0, n2: 0 };

  function terrainAt(x, z) {
    const r = Math.hypot(x, z);
    const dp = nearestPath(x, z);
    const pathK = 1 - smooth(PATH_W * 0.5, PATH_W * 0.5 + 0.025, dp);
    const shoulder = 1 - smooth(PATH_W * 0.5, PATH_W * 0.5 + 0.08, dp);
    let flat = 0;
    for (let i = 0; i < FLATS.length; i += 1) {
      const f = FLATS[i];
      const v = 1 - smooth(f.r, f.r + 0.08, Math.hypot(x - f.x, z - f.z));
      if (v > flat) flat = v;
    }
    const n = fbm(x * 2.3 + 11, z * 2.3 + 7);
    const n2 = fbm(x * 7 + 3, z * 7 - 5);
    const rimK = smooth(0.72, 1.06, r);
    let h = (n - 0.5) * 0.035 + rimK * (0.02 + n * 0.075) + (n2 - 0.5) * 0.006;
    h *= (1 - flat) * (1 - shoulder * 0.85);
    h -= pathK * 0.011;
    const poolK = 1 - smooth(POOL.r * 0.7, POOL.r + 0.02, Math.hypot(x - POOL.x, z - POOL.z));
    const streamK = 1 - smooth(0.014, 0.034, segDist(x, z, STREAM.ax, STREAM.az, STREAM.bx, STREAM.bz));
    const waterK = poolK > streamK ? poolK : streamK;
    h = h * (1 - waterK) - waterK * 0.022;
    const t0 = clamp(n * 1.2 - 0.1, 0, 1);
    let cr = _colA.r + (_colB.r - _colA.r) * t0;
    let cg = _colA.g + (_colB.g - _colA.g) * t0;
    let cb = _colA.b + (_colB.b - _colA.b) * t0;
    const tDry = rimK * 0.3 * n2;
    cr += (_colDry.r - cr) * tDry;
    cg += (_colDry.g - cg) * tDry;
    cb += (_colDry.b - cb) * tDry;
    const mul = 0.9 + n2 * 0.2;
    cr *= mul; cg *= mul; cb *= mul;
    const tSh = shoulder * 0.75;
    cr += (_colDirt.r - cr) * tSh;
    cg += (_colDirt.g - cg) * tSh;
    cb += (_colDirt.b - cb) * tSh;
    const tFl = flat * 0.28;
    cr += (_colDirt.r - cr) * tFl;
    cg += (_colDirt.g - cg) * tFl;
    cb += (_colDirt.b - cb) * tFl;
    cr += (_colSand.r - cr) * pathK;
    cg += (_colSand.g - cg) * pathK;
    cb += (_colSand.b - cb) * pathK;
    cr += (_colBed.r - cr) * waterK;
    cg += (_colBed.g - cg) * waterK;
    cb += (_colBed.b - cb) * waterK;
    _tCol.r = cr; _tCol.g = cg; _tCol.b = cb;
    _tOut.y = TOP + h; _tOut.pathK = pathK; _tOut.waterK = waterK;
    _tOut.flat = flat; _tOut.rimK = rimK; _tOut.n = n; _tOut.n2 = n2;
    return _tOut;
  }

  // Direct typed-array indexed vertex normal computation (identical to
  // BufferGeometry.computeVertexNormals, without per-triangle JS method calls).
  function fastComputeIndexedNormals(pos, idx) {
    const nrm = new Float32Array(pos.length);
    for (let i = 0, len = idx.length; i < len; i += 3) {
      const i0 = idx[i] * 3, i1 = idx[i + 1] * 3, i2 = idx[i + 2] * 3;
      const bx = pos[i1], by = pos[i1 + 1], bz = pos[i1 + 2];
      const cbX = pos[i2] - bx, cbY = pos[i2 + 1] - by, cbZ = pos[i2 + 2] - bz;
      const abX = pos[i0] - bx, abY = pos[i0 + 1] - by, abZ = pos[i0 + 2] - bz;
      const nx = cbY * abZ - cbZ * abY;
      const ny = cbZ * abX - cbX * abZ;
      const nz = cbX * abY - cbY * abX;
      nrm[i0] += nx; nrm[i0 + 1] += ny; nrm[i0 + 2] += nz;
      nrm[i1] += nx; nrm[i1 + 1] += ny; nrm[i1 + 2] += nz;
      nrm[i2] += nx; nrm[i2 + 1] += ny; nrm[i2 + 2] += nz;
    }
    for (let i = 0, len = nrm.length; i < len; i += 3) {
      const x = nrm[i], y = nrm[i + 1], z = nrm[i + 2];
      const inv = 1 / (Math.hypot(x, y, z) || 1);
      nrm[i] = x * inv; nrm[i + 1] = y * inv; nrm[i + 2] = z * inv;
    }
    return nrm;
  }

  // ───────────────────────────── island ─────────────────────────────
  const NR = 46;
  const NS = 224;
  const NC = 24;
  const edgeRs = new Float32Array(NS);
  const cosNS = new Float32Array(NS);
  const sinNS = new Float32Array(NS);
  for (let s = 0; s < NS; s += 1) {
    const th = (s / NS) * TAU;
    cosNS[s] = Math.cos(th);
    sinNS[s] = Math.sin(th);
    edgeRs[s] = edgeR(th);
  }

  (function buildIsland() {
    const topVCount = 1 + NR * NS;
    const pos = new Float32Array(topVCount * 3);
    const col = new Float32Array(topVCount * 3);
    const idx = new Uint16Array(NS * 3 + (NR - 1) * NS * 6);
    const centre = terrainAt(0, 0);
    pos[0] = 0; pos[1] = centre.y; pos[2] = 0;
    col[0] = centre.col.r; col[1] = centre.col.g; col[2] = centre.col.b;
    const edgeY = new Float32Array(NS);
    let po = 3;
    for (let k = 1; k <= NR; k += 1) {
      const rr = k / NR;
      for (let s = 0; s < NS; s += 1) {
        const r = rr * edgeRs[s];
        const x = cosNS[s] * r;
        const z = sinNS[s] * r;
        const t = terrainAt(x, z);
        let y = t.y;
        if (k === NR) {
          y -= 0.006;
          edgeY[s] = y;
        }
        pos[po] = x; pos[po + 1] = y; pos[po + 2] = z;
        col[po] = t.col.r; col[po + 1] = t.col.g; col[po + 2] = t.col.b;
        po += 3;
      }
    }
    let io = 0;
    for (let s = 0; s < NS; s += 1) {
      idx[io++] = 0;
      idx[io++] = 1 + ((s + 1) % NS);
      idx[io++] = 1 + s;
    }
    for (let k = 1; k < NR; k += 1) {
      const a0 = 1 + (k - 1) * NS;
      const b0 = 1 + k * NS;
      for (let s = 0; s < NS; s += 1) {
        const s1 = (s + 1) % NS;
        idx[io++] = a0 + s; idx[io++] = a0 + s1; idx[io++] = b0 + s;
        idx[io++] = a0 + s1; idx[io++] = b0 + s1; idx[io++] = b0 + s;
      }
    }
    const top = new THREE.BufferGeometry();
    top.setAttribute("position", new THREE.BufferAttribute(pos, 3));
    top.setAttribute("normal", new THREE.BufferAttribute(fastComputeIndexedNormals(pos, idx), 3));
    top.setAttribute("color", new THREE.BufferAttribute(col, 3));
    top.setIndex(new THREE.BufferAttribute(idx, 1));
    track(top);
    const topMesh = new THREE.Mesh(top, std(0xffffff, { vc: true, rough: 0.92 }));
    topMesh.receiveShadow = true;
    topMesh.userData.pick = { terrain: true };
    world.add(topMesh);

    // Cliffs: stratified sandstone tapering to a floating tip, faceted.
    const cliffVCount = (NC + 1) * NS + 1;
    const cp = new Float32Array(cliffVCount * 3);
    const cc = new Float32Array(cliffVCount * 3);
    const ci = new Uint16Array(NC * NS * 6 + NS * 3);
    const BANDS = [0xd99c6c, 0xb8704e, 0xe9b987, 0x9b5b47, 0xcf8b62, 0x7f4b45, 0xe0a877].map(
      (hex) => new THREE.Color(hex),
    );
    const grassTopR = _colA.r * 0.85, grassTopG = _colA.g * 0.85, grassTopB = _colA.b * 0.85;
    let cpo = 0;
    for (let j = 0; j <= NC; j += 1) {
      const t = j / NC;
      const tt = j === 0 ? 0 : (j - 1) / (NC - 1);
      const prof = j === 0 ? 0 : (1 - Math.pow(tt, 1.7) * 0.94) * (1 + 0.05 * Math.sin(tt * Math.PI));
      const ledge = j === 0 ? 0 : (Math.floor(tt * 6) % 2) * 0.022;
      const yBase = j === 0 ? 0 : lerp(TOP - 0.024, TIP_Y + 0.02, Math.pow(tt, 0.92));
      const j1Bump = j === 1 ? 0.012 : 0;
      for (let s = 0; s < NS; s += 1) {
        const th = (s / NS) * TAU;
        const n = noise2(th * 5.3, t * 7.1);
        let r;
        let y;
        if (j === 0) {
          r = edgeRs[s];
          y = edgeY[s];
        } else {
          r = edgeRs[s] * (prof + ledge) * (1 + (n - 0.5) * 0.09) + j1Bump;
          y = yBase + (n - 0.5) * 0.02;
        }
        cp[cpo] = cosNS[s] * r; cp[cpo + 1] = y; cp[cpo + 2] = sinNS[s] * r;
        let cr, cg, cb;
        if (j === 0) {
          cr = grassTopR; cg = grassTopG; cb = grassTopB;
        } else if (y > TOP - 0.03) {
          cr = _colSoil.r; cg = _colSoil.g; cb = _colSoil.b;
        } else {
          const k = Math.floor((TOP - y + n * 0.018) / 0.036);
          const bc = BANDS[((k % BANDS.length) + BANDS.length) % BANDS.length];
          const mix = smooth(TIP_Y + 0.34, TIP_Y + 0.04, y) * 0.85;
          cr = bc.r + (_colCliffDeep.r - bc.r) * mix;
          cg = bc.g + (_colCliffDeep.g - bc.g) * mix;
          cb = bc.b + (_colCliffDeep.b - bc.b) * mix;
        }
        const shade = 0.88 + hash2(s, j) * 0.24;
        cc[cpo] = cr * shade; cc[cpo + 1] = cg * shade; cc[cpo + 2] = cb * shade;
        cpo += 3;
      }
    }
    const tipIndex = (NC + 1) * NS;
    cp[cpo] = 0.02; cp[cpo + 1] = TIP_Y - 0.03; cp[cpo + 2] = -0.01;
    cc[cpo] = _colTip.r; cc[cpo + 1] = _colTip.g; cc[cpo + 2] = _colTip.b;
    let cio = 0;
    for (let j = 0; j < NC; j += 1) {
      for (let s = 0; s < NS; s += 1) {
        const s1 = (s + 1) % NS;
        const a = j * NS + s;
        const b = j * NS + s1;
        const c = (j + 1) * NS + s;
        const d = (j + 1) * NS + s1;
        ci[cio++] = a; ci[cio++] = b; ci[cio++] = c;
        ci[cio++] = b; ci[cio++] = d; ci[cio++] = c;
      }
    }
    for (let s = 0; s < NS; s += 1) {
      ci[cio++] = NC * NS + s;
      ci[cio++] = NC * NS + ((s + 1) % NS);
      ci[cio++] = tipIndex;
    }
    const cliff = new THREE.BufferGeometry();
    cliff.setAttribute("position", new THREE.BufferAttribute(cp, 3));
    cliff.setAttribute("normal", new THREE.BufferAttribute(fastComputeIndexedNormals(cp, ci), 3));
    cliff.setAttribute("color", new THREE.BufferAttribute(cc, 3));
    cliff.setIndex(new THREE.BufferAttribute(ci, 1));
    track(cliff);
    const cliffMesh = new THREE.Mesh(cliff, M.vcFlat);
    cliffMesh.castShadow = true;
    cliffMesh.receiveShadow = true;
    world.add(cliffMesh);

    for (let i = 0; i < 9; i += 1) {
      const a = sr(0, TAU);
      const tt = sr(0.55, 0.92);
      const r = R_TOP * (1 - Math.pow(tt, 1.7) * 0.94) * 0.86;
      const y = lerp(TOP - 0.024, TIP_Y + 0.02, Math.pow(tt, 0.92));
      const h = sr(0.04, 0.09) * (1.2 - tt * 0.5);
      const c = new THREE.Mesh(
        geo("crystal", () => new THREE.OctahedronGeometry(1, 0)),
        i % 3 === 0 ? M.violet : M.teal,
      );
      c.scale.set(h * 0.28, h, h * 0.28);
      c.position.set(Math.cos(a) * r, y - h * 0.55, Math.sin(a) * r);
      c.rotation.set(Math.sin(a) * 0.35, sr(0, TAU), -Math.cos(a) * 0.35);
      world.add(c);
    }
    const tipGlow = glowSprite(C.teal, 0.22, 0.45);
    tipGlow.position.set(0.02, TIP_Y - 0.01, -0.01);
    world.add(tipGlow);
  })();

  // Floating shards orbiting below the island.
  const shards = [];
  for (let i = 0; i < 6; i += 1) {
    const g2 = new THREE.DodecahedronGeometry(1, 0);
    const m = new THREE.Mesh(
      mergeParts([P(g2, [0xb8704e, 0xd99c6c, 0x7f4b45][i % 3], [0, 0, 0], [0, 0, 0], [1, 0.7, 1])], 0.25),
      M.vcFlat,
    );
    const s = sr(0.03, 0.06);
    m.scale.setScalar(s);
    m.castShadow = true;
    m.userData = {
      a: sr(0, TAU),
      r: sr(0.75, 1.15),
      y: sr(TIP_Y + 0.06, TOP - 0.2),
      sp: sr(0.08, 0.18) * (i % 2 ? 1 : -1),
      ph: sr(0, TAU),
    };
    world.add(m);
    shards.push(m);
  }

  // ───────────────────────────── water ─────────────────────────────
  function ribbon(points, widths, side, speed) {
    const pos = [];
    const uv = [];
    const idx = [];
    const n = points.length;
    for (let i = 0; i < n; i += 1) {
      const p = points[i];
      const w = widths[i] * 0.5;
      pos.push(
        p.x - side.x * w,
        p.y - side.y * w,
        p.z - side.z * w,
        p.x + side.x * w,
        p.y + side.y * w,
        p.z + side.z * w,
      );
      const v = i / (n - 1);
      // The unlit water shader uses the otherwise unused RGB attribute as
      // (u,v,flow speed). No texture upload or per-frame remeshing needed.
      uv.push(0, v, speed, 1, v, speed);
      if (i < n - 1) {
        const a = i * 2;
        idx.push(a, a + 2, a + 1, a + 1, a + 2, a + 3);
      }
    }
    const g2 = new THREE.BufferGeometry();
    g2.setAttribute("position", new THREE.Float32BufferAttribute(pos, 3));
    g2.setAttribute("color", new THREE.Float32BufferAttribute(uv, 3));
    g2.setIndex(idx);
    g2.computeVertexNormals();
    return track(g2);
  }
  const fallDir = new THREE.Vector3(Math.cos(rimAngle), 0, Math.sin(rimAngle));
  const fallSide = new THREE.Vector3(-fallDir.z, 0, fallDir.x);
  const lipR = edgeR(rimAngle) - 0.015;
  const fallPts = [];
  const fallW = [];
  for (let i = 0; i <= 28; i += 1) {
    const t = i / 28;
    // Carry the stream over the protruding sandstone lip before dropping.
    const out = lipR + 0.108 * Math.sin(Math.min(1, t * 5) * Math.PI * 0.5) + t * 0.02;
    const y = TOP - 0.011 - Math.pow(Math.max(0, (t - 0.13) / 0.87), 1.15) * (TOP - 0.05);
    fallPts.push(new THREE.Vector3(fallDir.x * out, y, fallDir.z * out));
    fallW.push(0.07 + t * 0.06);
  }
  const waterfall = new THREE.Mesh(
    ribbon(fallPts, fallW, fallSide, 2.6),
    shaderMat(10, {}, { side: THREE.DoubleSide }),
  );
  waterfall.raycast = noRaycast;
  waterfall.renderOrder = 2;
  world.add(waterfall);
  const FALL_BOTTOM = fallPts[fallPts.length - 1].clone();

  const streamPts = [];
  const streamW = [];
  for (let i = 0; i <= 8; i += 1) {
    const t = i / 8;
    const x = lerp(STREAM.ax, STREAM.bx + fallDir.x * 0.01, t);
    const z = lerp(STREAM.az, STREAM.bz + fallDir.z * 0.01, t);
    streamPts.push(new THREE.Vector3(x, TOP - 0.012, z));
    streamW.push(0.04);
  }
  const streamDir = new THREE.Vector3(STREAM.bx - STREAM.ax, 0, STREAM.bz - STREAM.az).normalize();
  const stream = new THREE.Mesh(
    ribbon(streamPts, streamW, new THREE.Vector3(-streamDir.z, 0, streamDir.x), 1.4),
    shaderMat(10, {}, { side: THREE.DoubleSide }),
  );
  stream.raycast = noRaycast;
  world.add(stream);

  const pool = new THREE.Mesh(
    geo("pool", () => new THREE.CircleGeometry(POOL.r * 0.95, 48).rotateX(-Math.PI / 2)),
    shaderMat(14),
  );
  pool.position.set(POOL.x, TOP - 0.012, POOL.z);
  pool.raycast = noRaycast;
  world.add(pool);

  // ───────────────────────────── road ─────────────────────────────
  (function buildRoad() {
    const cob = new THREE.DodecahedronGeometry(1, 0);
    const cobbles = [];
    const edges = [];
    const step = 0.021;
    for (let d = 0.02; d < pathLen - 0.02; d += step) {
      const p = samplePath(d, {});
      const nx = -p.tz;
      const nz = p.tx;
      for (let k = 0; k < 4; k += 1) {
        const off = (k - 1.5) * 0.026 + sr(-0.006, 0.006);
        cobbles.push({
          x: p.x + nx * off + sr(-0.004, 0.004),
          z: p.z + nz * off + sr(-0.004, 0.004),
          s: sr(0.009, 0.013),
          yaw: sr(0, TAU),
        });
      }
      if (Math.floor(d / step) % 2 === 0) {
        for (const side of [-1, 1]) {
          const off = side * (PATH_W * 0.5 + 0.004);
          edges.push({ x: p.x + nx * off, z: p.z + nz * off, s: sr(0.011, 0.016), yaw: sr(0, TAU) });
        }
      }
    }
    const make = (list, h, colors, flat) => {
      const palette = colors.map((hx) => hexColor(hx));
      const mesh = new THREE.InstancedMesh(cob, std(0xffffff, { rough: 0.9, flat: true }), list.length);
      for (let i = 0; i < list.length; i += 1) {
        const c = list[i];
        const y = terrainAt(c.x, c.z).y;
        mesh.setMatrixAt(
          i,
          mtx([c.x, y + (flat ? 0.0005 : 0.004), c.z], [sr(-0.2, 0.2), c.yaw, sr(-0.2, 0.2)], [c.s, c.s * h, c.s]),
        );
        mesh.setColorAt(i, _c.copy(palette[(Math.random() * palette.length) | 0]).multiplyScalar(sr(0.85, 1.12)));
      }
      mesh.instanceMatrix.needsUpdate = true;
      if (mesh.instanceColor) mesh.instanceColor.needsUpdate = true;
      mesh.computeBoundingSphere();
      mesh.receiveShadow = true;
      mesh.raycast = noRaycast;
      world.add(mesh);
      track(cob);
    };
    make(cobbles, 0.32, [0xae9370, 0x9c8062, 0xbba07c, 0x8a7258], true);
    make(edges, 0.7, [0x7a6f64, 0x8a7f72, 0x645a52], false);
  })();

  // ───────────────────────────── vegetation & props ─────────────────────────────
  const avoid = (x, z, pathGap, extra = 0) => {
    if (nearestPath(x, z) < pathGap) return true;
    for (const [px, pz] of PAD_PTS) if (Math.hypot(x - px, z - pz) < 0.12 + extra) return true;
    if (Math.hypot(x - BASTION.x, z - BASTION.z) < 0.3 + extra) return true;
    if (Math.hypot(x - PORTAL.x, z - PORTAL.z) < 0.22 + extra) return true;
    if (Math.hypot(x - POOL.x, z - POOL.z) < POOL.r + 0.04 + extra) return true;
    if (segDist(x, z, STREAM.ax, STREAM.az, STREAM.bx, STREAM.bz) < 0.04 + extra) return true;
    return false;
  };
  function scatter(count, minR, maxR, pathGap, extra, rimBias) {
    const out = [];
    let guard = 0;
    const extra2 = extra > 0 ? extra * extra : 0;
    while (out.length < count && guard < count * 60) {
      guard += 1;
      const th = sr(0, TAU);
      const r = lerp(minR, maxR, Math.pow(srand(), rimBias));
      const x = Math.cos(th) * r;
      const z = Math.sin(th) * r;
      if (r > edgeR(th) - 0.05) continue;
      if (avoid(x, z, pathGap, extra)) continue;
      if (extra2 > 0) {
        let tooClose = false;
        for (let i = 0; i < out.length; i += 1) {
          const dx = out[i].x - x, dz = out[i].z - z;
          if (dx * dx + dz * dz < extra2) { tooClose = true; break; }
        }
        if (tooClose) continue;
      }
      out.push({ x, z, y: terrainAt(x, z).y });
    }
    return out;
  }

  const pineGeo = mergeParts(
    [
      P(new THREE.CylinderGeometry(0.006, 0.009, 0.05, 5), C.woodDark, [0, 0.025, 0]),
      P(new THREE.ConeGeometry(0.042, 0.06, 7), 0x2c7a48, [0, 0.06, 0]),
      P(new THREE.ConeGeometry(0.034, 0.055, 7), 0x3c9652, [0, 0.093, 0]),
      P(new THREE.ConeGeometry(0.024, 0.048, 7), 0x58b462, [0, 0.124, 0]),
    ],
    0.16,
  );
  const roundGeo = mergeParts(
    [
      P(new THREE.CylinderGeometry(0.006, 0.009, 0.05, 5), C.woodDark, [0, 0.025, 0]),
      P(new THREE.IcosahedronGeometry(0.038, 0), 0xffffff, [0, 0.074, 0]),
      P(new THREE.IcosahedronGeometry(0.026, 0), 0xf2f2f2, [0.022, 0.06, 0.012]),
      P(new THREE.IcosahedronGeometry(0.024, 0), 0xe8e8e8, [-0.018, 0.088, -0.01]),
    ],
    0.18,
  );
  const treeMat = windify(std(0xffffff, { vc: true, rough: 0.85, flat: true }), 0.07, "wind-tree");
  function plant(list, g2, colors, scaleR) {
    const palette = colors.map((hx) => hexColor(hx));
    const mesh = new THREE.InstancedMesh(g2, treeMat, list.length);
    for (let i = 0; i < list.length; i += 1) {
      const t = list[i];
      const s = sr(scaleR[0], scaleR[1]);
      mesh.setMatrixAt(
        i,
        mtx([t.x, t.y - 0.004, t.z], [sr(-0.08, 0.08), sr(0, TAU), sr(-0.08, 0.08)], [s, s * sr(0.9, 1.2), s]),
      );
      mesh.setColorAt(i, palette[(srand() * palette.length) | 0]);
    }
    mesh.instanceMatrix.needsUpdate = true;
    if (mesh.instanceColor) mesh.instanceColor.needsUpdate = true;
    mesh.computeBoundingSphere();
    mesh.castShadow = true;
    mesh.receiveShadow = true;
    world.add(mesh);
  }
  const treeSpots = scatter(54, 0.2, 1.06, 0.13, 0.07, 0.45);
  plant(
    treeSpots.filter((_, i) => i % 3 !== 0),
    pineGeo,
    [0xffffff, 0xe8f5e8, 0xd6e8d0],
    [0.75, 1.25],
  );
  plant(
    treeSpots.filter((_, i) => i % 3 === 0),
    roundGeo,
    [0x4fa04a, 0x6cbc4e, 0x8fd05a, 0xf4a6c0, 0xffc860, 0x5fb85a],
    [0.8, 1.2],
  );

  (function rocks() {
    const spots = scatter(34, 0.25, 1.08, 0.1, 0.03, 0.4);
    const mesh = new THREE.InstancedMesh(
      geo("rock", () => new THREE.DodecahedronGeometry(1, 0)),
      std(0xffffff, { flat: true, rough: 0.9 }),
      spots.length,
    );
    const rockPal = [0x9a8f80, 0x80776c, 0xb2a690, 0x6f6a72].map((hx) => hexColor(hx));
    for (let i = 0; i < spots.length; i += 1) {
      const t = spots[i];
      const s = sr(0.012, 0.034);
      mesh.setMatrixAt(
        i,
        mtx(
          [t.x, t.y + s * 0.2, t.z],
          [sr(0, TAU), sr(0, TAU), sr(0, TAU)],
          [s, s * sr(0.55, 0.9), s * sr(0.8, 1.2)],
        ),
      );
      mesh.setColorAt(i, rockPal[(srand() * 4) | 0]);
    }
    mesh.instanceMatrix.needsUpdate = true;
    if (mesh.instanceColor) mesh.instanceColor.needsUpdate = true;
    mesh.computeBoundingSphere();
    mesh.castShadow = true;
    mesh.receiveShadow = true;
    world.add(mesh);
  })();

  (function grass() {
    const blade = new THREE.BufferGeometry();
    const v = [];
    for (let k = 0; k < 3; k += 1) {
      const a = (k / 3) * TAU + 0.3;
      const lean = 0.006;
      const cx = Math.cos(a);
      const cz = Math.sin(a);
      v.push(-0.0045 * cz, 0, 0.0045 * cx, 0.0045 * cz, 0, -0.0045 * cx, cx * lean, 0.03 + k * 0.004, cz * lean);
    }
    blade.setAttribute("position", new THREE.Float32BufferAttribute(v, 3));
    blade.computeVertexNormals();
    track(blade);
    const spots = scatter(240, 0.12, 1.08, 0.085, 0.0, 0.7);
    const mat = windify(std(0xffffff, { rough: 0.9 }), 0.35, "wind-grass");
    mat.side = THREE.DoubleSide;
    const mesh = new THREE.InstancedMesh(blade, mat, spots.length);
    const grassPal = [0x5fae4a, 0x7cc455, 0x9fd45e, 0x4c9a44].map((hx) => hexColor(hx));
    for (let i = 0; i < spots.length; i += 1) {
      const t = spots[i];
      const s = sr(0.7, 1.35);
      mesh.setMatrixAt(i, mtx([t.x, t.y - 0.002, t.z], [0, sr(0, TAU), 0], s));
      mesh.setColorAt(i, grassPal[(srand() * 4) | 0]);
    }
    mesh.instanceMatrix.needsUpdate = true;
    if (mesh.instanceColor) mesh.instanceColor.needsUpdate = true;
    mesh.computeBoundingSphere();
    mesh.raycast = noRaycast;
    world.add(mesh);

    const fspots = scatter(110, 0.15, 1.06, 0.09, 0.0, 0.6);
    const fl = new THREE.InstancedMesh(
      geo("flower", () => new THREE.IcosahedronGeometry(0.0055, 0)),
      basic(0xffffff),
      fspots.length,
    );
    const flPal = [0xffd27a, 0xff8fb0, 0x8ff8e6, 0xfff4e0, 0xc6a8ff].map((hx) => hexColor(hx));
    for (let i = 0; i < fspots.length; i += 1) {
      const t = fspots[i];
      fl.setMatrixAt(i, mtx([t.x, t.y + 0.012 + sr(0, 0.01), t.z], [0, 0, 0], sr(0.7, 1.3)));
      fl.setColorAt(i, flPal[(srand() * 5) | 0]);
    }
    fl.instanceMatrix.needsUpdate = true;
    if (fl.instanceColor) fl.instanceColor.needsUpdate = true;
    fl.computeBoundingSphere();
    fl.raycast = noRaycast;
    world.add(fl);
  })();

  // Tall-grass bushes flanking the lane.
  (function bushes() {
    const blade = new THREE.BufferGeometry();
    const v = [];
    for (let k = 0; k < 3; k += 1) {
      const a = (k / 3) * TAU + 0.2;
      const cx = Math.cos(a);
      const cz = Math.sin(a);
      v.push(-0.006 * cz, 0, 0.006 * cx, 0.006 * cz, 0, -0.006 * cx, cx * 0.012, 0.055 + k * 0.006, cz * 0.012);
    }
    blade.setAttribute("position", new THREE.Float32BufferAttribute(v, 3));
    blade.computeVertexNormals();
    track(blade);
    const centres = [];
    for (let d = 0.45; d < pathLen - 0.45; d += 0.42) {
      const p = samplePath(d, {});
      for (const side of [-1, 1]) {
        if (srand() < 0.5) continue;
        const off = side * sr(0.12, 0.15);
        const x = p.x - p.tz * off;
        const z = p.z + p.tx * off;
        if (avoid(x, z, 0.105, -0.05) || Math.hypot(x, z) > 1.0) continue;
        centres.push({ x, z });
      }
    }
    const list = [];
    centres.forEach((c) => {
      for (let i = 0; i < 22; i += 1) {
        const a = sr(0, TAU);
        const r = Math.sqrt(srand()) * 0.04;
        const x = c.x + Math.cos(a) * r;
        const z = c.z + Math.sin(a) * r;
        list.push({ x, z, y: terrainAt(x, z).y, s: sr(0.8, 1.25) * (1 - r * 6) });
      }
    });
    const mat = windify(std(0xffffff), 0.22, "wind-bush");
    mat.side = THREE.DoubleSide;
    const mesh = new THREE.InstancedMesh(blade, mat, list.length);
    const bushPal = [0x2f7a3a, 0x3c8f42, 0x4aa04a, 0x2a6a36].map((hx) => hexColor(hx));
    for (let i = 0; i < list.length; i += 1) {
      const t = list[i];
      mesh.setMatrixAt(i, mtx([t.x, t.y - 0.003, t.z], [0, sr(0, TAU), 0], Math.max(0.5, t.s)));
      mesh.setColorAt(i, bushPal[(srand() * 4) | 0]);
    }
    mesh.instanceMatrix.needsUpdate = true;
    if (mesh.instanceColor) mesh.instanceColor.needsUpdate = true;
    mesh.computeBoundingSphere();
    mesh.castShadow = true;
    mesh.raycast = noRaycast;
    world.add(mesh);
  })();

  // Crystal clusters
  (function crystals() {
    const spots = [
      { x: PORTAL.x + 0.12, z: PORTAL.z + 0.17, m: M.rose },
      { x: PORTAL.x + 0.15, z: PORTAL.z - 0.14, m: M.violet },
      ...scatter(6, 0.6, 1.02, 0.15, 0.1, 0.3).map((s, i) => ({ x: s.x, z: s.z, m: i % 2 ? M.teal : M.violet })),
    ];
    spots.forEach((s) => {
      const y = terrainAt(s.x, s.z).y;
      const g2 = new THREE.Group();
      g2.position.set(s.x, y - 0.004, s.z);
      const n = 3 + ((srand() * 3) | 0);
      for (let i = 0; i < n; i += 1) {
        const c = new THREE.Mesh(
          geo("crystal", () => new THREE.OctahedronGeometry(1, 0)),
          s.m,
        );
        const h = sr(0.025, 0.055);
        c.scale.set(h * 0.32, h, h * 0.32);
        c.position.set(sr(-0.014, 0.014), h * 0.6, sr(-0.014, 0.014));
        c.rotation.set(sr(-0.45, 0.45), sr(0, TAU), sr(-0.45, 0.45));
        c.castShadow = true;
        g2.add(c);
      }
      world.add(g2);
    });
  })();

  // Lanterns along the road
  const lanternGlows = [];
  (function lanterns() {
    const postGeo = mergeParts(
      [
        P(new THREE.CylinderGeometry(0.0035, 0.0045, 0.075, 5), C.woodDark, [0, 0.0375, 0]),
        P(new THREE.BoxGeometry(0.018, 0.004, 0.004), C.woodDark, [0.006, 0.072, 0]),
        P(new THREE.ConeGeometry(0.011, 0.01, 4), C.iron, [0.014, 0.068, 0], [0, Math.PI / 4, 0]),
      ],
      0.1,
    );
    const lamp = geo("lamp", () => new THREE.BoxGeometry(0.009, 0.012, 0.009));
    for (let d = 0.4, i = 0; d < pathLen - 0.3; d += 0.62, i += 1) {
      const p = samplePath(d, {});
      const side = i % 2 ? 1 : -1;
      const x = p.x - p.tz * side * 0.1;
      const z = p.z + p.tx * side * 0.1;
      if (avoid(x, z, 0.075, -0.02)) continue;
      const y = terrainAt(x, z).y;
      const g2 = new THREE.Group();
      g2.position.set(x, y, z);
      g2.rotation.y = Math.atan2(-(p.x - x), -(p.z - z)) + Math.PI / 2;
      const post = new THREE.Mesh(postGeo, M.vc);
      post.castShadow = true;
      const bulb = new THREE.Mesh(lamp, M.window);
      bulb.position.set(0.014, 0.058, 0);
      const glow = glowSprite(C.warm, 0.07, 0.75);
      glow.position.copy(bulb.position);
      glow.userData.ph = sr(0, TAU);
      g2.add(post, bulb, glow);
      world.add(g2);
      lanternGlows.push(glow);
    }
  })();

  // ───────────────────────────── portal ─────────────────────────────
  // Enemy spawn: a dark red-stone shrine with a crimson crystal and a swirling gate.
  const portal = new THREE.Group();
  portal.position.set(PORTAL.x, terrainAt(PORTAL.x, PORTAL.z).y, PORTAL.z);
  portal.rotation.y = Math.atan2(startT.x, startT.z);
  world.add(portal);
  const vortexU = { uPower: { value: 0.6 } };
  const vortex = new THREE.Mesh(
    geo("vortex", () => new THREE.CircleGeometry(0.085, 64)),
    shaderMat(11, vortexU, { side: THREE.DoubleSide }),
  );
  vortex.position.y = 0.1;
  vortex.raycast = noRaycast;
  portal.add(vortex);
  const portalGem = new THREE.Group();
  portalGem.position.set(0, 0.27, 0);
  portal.add(portalGem);
  (function shrine() {
    const parts = [];
    parts.push(P(new THREE.CylinderGeometry(0.15, 0.165, 0.022, 6), 0x3a2632, [0, 0.011, 0], [0, Math.PI / 6, 0]));
    parts.push(P(new THREE.CylinderGeometry(0.13, 0.14, 0.012, 6), 0x5a3442, [0, 0.028, 0], [0, Math.PI / 6, 0]));
    [-1, 1].forEach((side) => {
      const x = side * 0.1;
      parts.push(P(new THREE.BoxGeometry(0.036, 0.024, 0.036), 0x3a2632, [x, 0.046, 0]));
      parts.push(P(new THREE.CylinderGeometry(0.014, 0.018, 0.17, 6), 0x7a2a36, [x, 0.14, 0]));
      parts.push(P(new THREE.CylinderGeometry(0.022, 0.016, 0.016, 6), C.gold, [x, 0.232, 0]));
      parts.push(P(new THREE.ConeGeometry(0.02, 0.05, 6), 0x7a2a36, [x, 0.265, 0]));
      for (let k = 0; k < 3; k += 1) {
        parts.push(
          P(
            new THREE.ConeGeometry(0.008, 0.035, 4),
            0x2c1c26,
            [x + side * 0.016, 0.09 + k * 0.045, 0],
            [0, 0, -side * 1.2],
          ),
        );
      }
    });
    const arc = Math.PI;
    parts.push(P(new THREE.TorusGeometry(0.1, 0.009, 6, 24, arc), 0x7a2a36, [0, 0.14, 0]));
    parts.push(P(new THREE.TorusGeometry(0.1, 0.004, 6, 24, arc), C.gold, [0, 0.14, 0.009]));
    parts.push(P(new THREE.TorusGeometry(0.1, 0.004, 6, 24, arc), C.gold, [0, 0.14, -0.009]));
    const mesh = new THREE.Mesh(mergeParts(parts, 0.1), M.vcFlat);
    mesh.castShadow = true;
    portal.add(mesh);
    const gem = new THREE.Mesh(
      geo("crystal", () => new THREE.OctahedronGeometry(1, 0)),
      M.rose,
    );
    gem.scale.set(0.024, 0.042, 0.024);
    portalGem.add(gem);
    const ring = new THREE.Mesh(
      geo("gem-ring", () => new THREE.TorusGeometry(0.04, 0.0028, 6, 48)),
      M.gold,
    );
    ring.rotation.x = Math.PI / 2;
    portalGem.add(ring, glowSprite(C.rose, 0.16, 0.7));
  })();
  const runeFrag = 7;
  const portalRune = new THREE.Mesh(
    geo("disc", () => new THREE.CircleGeometry(1, 64).rotateX(-Math.PI / 2)),
    shaderMat(
      runeFrag,
      { uColor: col3(C.rose), uGlow: { value: 0.6 }, uSpin: { value: 0.12 } },
      { additive: true },
    ),
  );
  portalRune.scale.setScalar(0.19);
  portalRune.position.y = 0.035;
  portalRune.raycast = noRaycast;
  portal.add(portalRune);

  // ───────────────────────────── bastion ─────────────────────────────
  // Your Nexus: a tiered white-gold platform, six blue-flame pillars, a crystal cradled by golden ribs.
  const bastion = new THREE.Group();
  bastion.position.set(BASTION.x, TOP, BASTION.z);
  bastion.rotation.y = Math.atan2(-endT.x, -endT.z);
  world.add(bastion);
  const bastionBody = new THREE.Group();
  bastion.add(bastionBody);
  (function buildNexus() {
    const parts = [];
    parts.push(
      P(new THREE.CylinderGeometry(0.21, 0.23, 0.03, 6), C.stoneDark, [0, 0.015, 0], [0, Math.PI / 6, 0]),
    );
    parts.push(P(new THREE.CylinderGeometry(0.2, 0.205, 0.008, 6), C.gold, [0, 0.034, 0], [0, Math.PI / 6, 0]));
    parts.push(P(new THREE.CylinderGeometry(0.17, 0.19, 0.026, 6), C.stone, [0, 0.051, 0], [0, Math.PI / 6, 0]));
    parts.push(P(new THREE.CylinderGeometry(0.12, 0.13, 0.022, 6), C.cream, [0, 0.075, 0], [0, Math.PI / 6, 0]));
    parts.push(P(new THREE.CylinderGeometry(0.115, 0.118, 0.006, 6), C.roof, [0, 0.089, 0], [0, Math.PI / 6, 0]));
    for (let i = 0; i < 6; i += 1) {
      const a = (i / 6) * TAU;
      const x = Math.cos(a) * 0.165;
      const z = Math.sin(a) * 0.165;
      parts.push(P(new THREE.CylinderGeometry(0.014, 0.018, 0.13, 6), C.cream, [x, 0.13, z]));
      parts.push(P(new THREE.CylinderGeometry(0.02, 0.02, 0.01, 6), C.gold, [x, 0.07, z]));
      parts.push(P(new THREE.CylinderGeometry(0.022, 0.016, 0.014, 6), C.gold, [x, 0.2, z]));
      parts.push(P(new THREE.CylinderGeometry(0.016, 0.022, 0.006, 6), C.roofDark, [x, 0.21, z]));
    }
    for (let i = 0; i < 4; i += 1) {
      const a = (i / 4) * TAU + Math.PI / 4;
      const rib = new THREE.TorusGeometry(0.11, 0.006, 6, 20, Math.PI * 0.62);
      rib.rotateZ(-Math.PI * 0.31 + Math.PI / 2);
      rib.translate(-0.11, 0, 0);
      parts.push(
        P(rib, C.gold, [Math.cos(a) * 0.03, 0.2, Math.sin(a) * 0.03], [0, -a + Math.PI, 0], [0.62, 1.0, 1]),
      );
    }
    parts.push(P(new THREE.CylinderGeometry(0.045, 0.06, 0.05, 8), C.stone, [0, 0.115, 0]));
    parts.push(P(new THREE.CylinderGeometry(0.05, 0.045, 0.012, 8), C.gold, [0, 0.146, 0]));
    const body = new THREE.Mesh(mergeParts(parts, 0.06), M.vcFlat);
    body.castShadow = true;
    body.receiveShadow = true;
    bastionBody.add(body);
    for (let i = 0; i < 6; i += 1) {
      const a = (i / 6) * TAU;
      const c = new THREE.Mesh(
        geo("crystal", () => new THREE.OctahedronGeometry(1, 0)),
        M.teal,
      );
      c.scale.set(0.009, 0.018, 0.009);
      c.position.set(Math.cos(a) * 0.165, 0.235, Math.sin(a) * 0.165);
      bastionBody.add(c);
      const g2 = glowSprite(C.teal, 0.06, 0.8);
      g2.position.copy(c.position);
      g2.userData.ph = sr(0, TAU);
      bastionBody.add(g2);
      lanternGlows.push(g2);
    }
    const plate = new THREE.Mesh(
      geo("disc", () => new THREE.CircleGeometry(1, 64).rotateX(-Math.PI / 2)),
      shaderMat(
        runeFrag,
        { uColor: col3(C.teal), uGlow: { value: 0.8 }, uSpin: { value: 0.05 } },
        { additive: true },
      ),
    );
    plate.scale.setScalar(0.13);
    plate.position.y = 0.093;
    plate.raycast = noRaycast;
    bastionBody.add(plate);
  })();
  const core = new THREE.Group();
  core.position.y = 0.3;
  bastion.add(core);
  const coreMat = std(0xbfe6ff, { emissive: 0x2a7cff, ei: 1.6, flat: true });
  const coreGem = new THREE.Mesh(
    geo("crystal", () => new THREE.OctahedronGeometry(1, 0)),
    coreMat,
  );
  coreGem.scale.set(0.04, 0.07, 0.04);
  coreGem.castShadow = true;
  core.add(coreGem);
  const coreRings = [0.062, 0.076].map((r, i) => {
    const ring = new THREE.Mesh(new THREE.TorusGeometry(r, 0.003, 6, 64), M.gold);
    track(ring.geometry);
    ring.rotation.x = Math.PI / 2 + (i ? 0.5 : -0.3);
    core.add(ring);
    return ring;
  });
  const coreGlow = glowSprite(C.teal, 0.28, 0.9);
  core.add(coreGlow);
  const beaconU = { uColor: col3(C.teal), uPower: { value: 1 } };
  const beacon = new THREE.Mesh(
    geo("beacon", () => new THREE.CylinderGeometry(0.02, 0.034, 0.6, 16, 1, true).translate(0, 0.3, 0)),
    shaderMat(12, beaconU, { additive: true, side: THREE.DoubleSide }),
  );
  beacon.raycast = noRaycast;
  core.add(beacon);
  const coreShards = [];
  for (let i = 0; i < 5; i += 1) {
    const s = new THREE.Mesh(
      geo("crystal", () => new THREE.OctahedronGeometry(1, 0)),
      M.teal,
    );
    s.scale.set(0.008, 0.015, 0.008);
    s.userData.a = (i / 5) * TAU;
    core.add(s);
    coreShards.push(s);
  }

  // ───────────────────────────── plots (pads) ─────────────────────────────
  const padGeo = mergeParts(
    [
      P(new THREE.CylinderGeometry(0.088, 0.096, 0.014, 6), C.stoneDark, [0, 0.007, 0], [0, Math.PI / 6, 0]),
      P(new THREE.CylinderGeometry(0.084, 0.088, 0.004, 6), C.gold, [0, 0.016, 0], [0, Math.PI / 6, 0]),
      P(new THREE.CylinderGeometry(0.078, 0.082, 0.006, 6), C.stone, [0, 0.021, 0], [0, Math.PI / 6, 0]),
    ],
    0.06,
  );
  const pads = PAD_PTS.map(([x, z], index) => {
    const g2 = new THREE.Group();
    g2.position.set(x, TOP, z);
    const base = new THREE.Mesh(padGeo, M.vcFlat);
    base.receiveShadow = true;
    base.castShadow = true;
    const rune = new THREE.Mesh(
      geo("disc", () => new THREE.CircleGeometry(1, 64).rotateX(-Math.PI / 2)),
      shaderMat(
        runeFrag,
        { uColor: col3(C.teal), uGlow: { value: 0.4 }, uSpin: { value: 0.08 } },
        { additive: true },
      ),
    );
    rune.scale.setScalar(0.074);
    rune.position.y = 0.0245;
    rune.raycast = noRaycast;
    const proxy = new THREE.Mesh(
      geo("padProxy", () => new THREE.CylinderGeometry(0.11, 0.11, 0.07, 10).translate(0, 0.035, 0)),
      M.hidden,
    );
    const pad = { index, x, z, group: g2, base, rune, tower: null, lift: 0, pop: 0 };
    base.userData.pick = { pad };
    proxy.userData.pick = { pad };
    g2.add(base, rune, proxy);
    g2.scale.setScalar(0.001);
    world.add(g2);
    return pad;
  });

  // ───────────────────────────── shared FX ─────────────────────────────
  const rangeU = { uColor: col3(C.amber), uOpacity: { value: 0 } };
  const rangeRing = new THREE.Mesh(
    geo("disc", () => new THREE.CircleGeometry(1, 64).rotateX(-Math.PI / 2)),
    shaderMat(8, rangeU, { additive: true }),
  );
  rangeRing.raycast = noRaycast;
  rangeRing.renderOrder = 3;
  rangeRing.visible = false;
  world.add(rangeRing);
  const rangeState = { target: null, r: 0.4, y: TOP, x: 0, z: 0, op: 0, want: 0 };

  function createParticles(max, additive) {
    const g2 = new THREE.BufferGeometry();
    const pos = new Float32Array(max * 3);
    const colA = new Float32Array(max * 3);
    const size = new Float32Array(max);
    const alpha = new Float32Array(max);
    g2.setAttribute("position", new THREE.BufferAttribute(pos, 3).setUsage(THREE.DynamicDrawUsage));
    g2.setAttribute("aColor", new THREE.BufferAttribute(colA, 3).setUsage(THREE.DynamicDrawUsage));
    g2.setAttribute("aSize", new THREE.BufferAttribute(size, 1).setUsage(THREE.DynamicDrawUsage));
    g2.setAttribute("aAlpha", new THREE.BufferAttribute(alpha, 1).setUsage(THREE.DynamicDrawUsage));
    g2.setDrawRange(0, 0);
    track(g2);
    const mat = basic(0xffffff, { transparent: true, additive, depthWrite: false });
    const pts = new THREE.Points(g2, mat);
    pts.frustumCulled = false;
    pts.raycast = noRaycast;
    pts.renderOrder = additive ? 6 : 5;
    const fx = new Float32Array(max), fy = new Float32Array(max), fz = new Float32Array(max);
    const fvx = new Float32Array(max), fvy = new Float32Array(max), fvz = new Float32Array(max);
    const flife = new Float32Array(max), fmax = new Float32Array(max);
    const fs0 = new Float32Array(max), fs1 = new Float32Array(max);
    const fr = new Float32Array(max), fg = new Float32Array(max), fb = new Float32Array(max), fa = new Float32Array(max);
    const fgrav = new Float32Array(max), fdrag = new Float32Array(max), fmode = new Float32Array(max);
    let n = 0;
    return {
      points: pts,
      material: mat,
      get count() {
        return n;
      },
      spawn(x, y, z, vx, vy, vz, life, s0, s1, hex, a = 1, grav = 0, drag = 0, mode = 0) {
        if (n >= max) return;
        const i = n;
        n += 1;
        fx[i] = x; fy[i] = y; fz[i] = z;
        fvx[i] = vx; fvy[i] = vy; fvz[i] = vz;
        flife[i] = life; fmax[i] = life;
        fs0[i] = s0; fs1[i] = s1;
        const hc = hexColor(hex);
        fr[i] = hc.r; fg[i] = hc.g; fb[i] = hc.b;
        const j = i * 3;
        colA[j] = hc.r; colA[j + 1] = hc.g; colA[j + 2] = hc.b;
        fa[i] = a;
        fgrav[i] = grav; fdrag[i] = drag; fmode[i] = mode;
      },
      update(dt) {
        let i = 0;
        while (i < n) {
          const lf = flife[i] - dt;
          if (lf <= 0) {
            n -= 1;
            if (i < n) {
              fx[i] = fx[n]; fy[i] = fy[n]; fz[i] = fz[n];
              fvx[i] = fvx[n]; fvy[i] = fvy[n]; fvz[i] = fvz[n];
              flife[i] = flife[n]; fmax[i] = fmax[n];
              fs0[i] = fs0[n]; fs1[i] = fs1[n];
              fr[i] = fr[n]; fg[i] = fg[n]; fb[i] = fb[n]; fa[i] = fa[n];
              const ji = i * 3, jn = n * 3;
              colA[ji] = colA[jn]; colA[ji + 1] = colA[jn + 1]; colA[ji + 2] = colA[jn + 2];
              fgrav[i] = fgrav[n]; fdrag[i] = fdrag[n]; fmode[i] = fmode[n];
            }
            continue;
          }
          flife[i] = lf;
          const dr = Math.max(0, 1 - fdrag[i] * dt);
          const vx = fvx[i] * dr;
          const vy = fvy[i] * dr - fgrav[i] * dt;
          const vz = fvz[i] * dr;
          fvx[i] = vx; fvy[i] = vy; fvz[i] = vz;
          const nx = fx[i] + vx * dt;
          const ny = fy[i] + vy * dt;
          const nz = fz[i] + vz * dt;
          fx[i] = nx; fy[i] = ny; fz[i] = nz;
          const t = 1 - lf / fmax[i];
          const j = i * 3;
          pos[j] = nx; pos[j + 1] = ny; pos[j + 2] = nz;
          size[i] = fs0[i] + (fs1[i] - fs0[i]) * t;
          alpha[i] = fa[i] * (fmode[i] > 0.5 ? Math.sin(t * Math.PI) : (1 - t) * (1 - t * 0.3));
          i += 1;
        }
        g2.setDrawRange(0, n);
        g2.attributes.position.needsUpdate = true;
        g2.attributes.aSize.needsUpdate = true;
        g2.attributes.aAlpha.needsUpdate = true;
      },
      clear() {
        n = 0;
        g2.setDrawRange(0, 0);
      },
    };
  }
  const glow = createParticles(1100, true);
  const haze = createParticles(240, false);
  fxRoot.add(haze.points, glow.points);

  function burst(x, y, z, hex, n, speed, size, life, grav = 0.5, up = 0.4) {
    n = Math.max(1, Math.round(n * FX.k));
    for (let i = 0; i < n; i += 1) {
      const th = Math.random() * TAU;
      const ph = Math.acos(rand(-0.2, 1));
      const sp = speed * rand(0.35, 1);
      glow.spawn(
        x,
        y,
        z,
        Math.cos(th) * Math.sin(ph) * sp,
        Math.cos(ph) * sp + up * speed,
        Math.sin(th) * Math.sin(ph) * sp,
        life * rand(0.6, 1.2),
        size * rand(0.6, 1.2),
        size * 0.15,
        hex,
        1,
        grav,
        1.8,
      );
    }
  }
  function puff(x, y, z, hex, n, size, life, spread = 0.03, rise = 0.04, a = 0.5) {
    n = Math.max(1, Math.round(n * FX.k));
    for (let i = 0; i < n; i += 1) {
      const th = Math.random() * TAU;
      haze.spawn(
        x + Math.cos(th) * spread * Math.random(),
        y,
        z + Math.sin(th) * spread * Math.random(),
        Math.cos(th) * spread * 1.6,
        rise * rand(0.5, 1.4),
        Math.sin(th) * spread * 1.6,
        life * rand(0.7, 1.3),
        size * 0.5,
        size * rand(1, 1.6),
        hex,
        a,
        -0.01,
        1.4,
        1,
      );
    }
  }

  const shockFrag = 9;
  const shocks = [];
  for (let i = 0; i < 14; i += 1) {
    const mesh = new THREE.Mesh(
      geo("disc", () => new THREE.CircleGeometry(1, 64).rotateX(-Math.PI / 2)),
      shaderMat(
        shockFrag,
        { uColor: col3(0xffffff), uOpacity: { value: 0 }, uInner: { value: 0.8 } },
        { additive: true },
      ),
    );
    mesh.visible = false;
    mesh.raycast = noRaycast;
    mesh.renderOrder = 4;
    fxRoot.add(mesh);
    shocks.push({ mesh, t: 0, dur: 1, r: 0.1, live: false });
  }
  function shock(x, y, z, hex, r, dur = 0.5, inner = 0.78) {
    const s = shocks.find((o) => !o.live) || shocks[0];
    s.live = true;
    s.t = 0;
    s.dur = dur;
    s.r = r;
    s.mesh.visible = true;
    s.mesh.position.set(x, y, z);
    s.mesh.material.uniforms.uColor.value.setHex(hex);
    s.mesh.material.uniforms.uInner.value = inner;
  }

  const beamMatFrag = 4;
  const beams = [];
  for (let i = 0; i < 8; i += 1) {
    const mesh = new THREE.Mesh(
      geo("beam", () => new THREE.CylinderGeometry(1, 1, 1, 10, 1, true).translate(0, 0.5, 0)),
      shaderMat(
        beamMatFrag,
        { uColor: col3(C.teal), uOpacity: { value: 0 } },
        { additive: true, side: THREE.DoubleSide },
      ),
    );
    mesh.visible = false;
    mesh.raycast = noRaycast;
    mesh.renderOrder = 4;
    fxRoot.add(mesh);
    beams.push({ mesh, t: 0, dur: 0.2, w: 0.008, live: false });
  }
  function beam(from, to, hex, w = 0.008, dur = 0.22) {
    const b = beams.find((o) => !o.live) || beams[0];
    b.live = true;
    b.t = 0;
    b.dur = dur;
    b.w = w;
    const dir = _v1.copy(to).sub(from);
    const len = dir.length();
    b.mesh.position.copy(from);
    b.mesh.quaternion.setFromUnitVectors(Y_AXIS, dir.normalize());
    b.mesh.scale.set(w, len, w);
    b.mesh.material.uniforms.uColor.value.setHex(hex);
    b.mesh.visible = true;
  }

  const pillars = [];
  for (let i = 0; i < 4; i += 1) {
    const mesh = new THREE.Mesh(
      geo("pillar", () => new THREE.CylinderGeometry(1, 1, 1, 24, 1, true).translate(0, 0.5, 0)),
      shaderMat(12, { uColor: col3(C.teal), uOpacity: { value: 0 } }, { additive: true }),
    );
    mesh.visible = false;
    mesh.raycast = noRaycast;
    fxRoot.add(mesh);
    pillars.push({ mesh, t: 0, live: false });
  }
  function pillar(x, y, z, hex) {
    const p = pillars.find((o) => !o.live) || pillars[0];
    p.live = true;
    p.t = 0;
    p.mesh.position.set(x, y, z);
    p.mesh.material.uniforms.uColor.value.setHex(hex);
    p.mesh.visible = true;
  }

  const flashes = [];
  for (let i = 0; i < 10; i += 1) {
    const s = glowSprite(0xffffff, 0.1, 0);
    s.visible = false;
    s.renderOrder = 7;
    fxRoot.add(s);
    flashes.push({ s, t: 0, dur: 0.15, size: 0.1, live: false });
  }
  function flash(x, y, z, hex, size, dur = 0.16) {
    const f = flashes.find((o) => !o.live) || flashes[0];
    f.live = true;
    f.t = 0;
    f.dur = dur;
    f.size = size;
    f.s.position.set(x, y, z);
    f.s.material.color.setHex(hex);
    f.s.visible = true;
  }

  const coins = [];
  const coinGeo = geo("coin", () => new THREE.CylinderGeometry(0.011, 0.011, 0.0028, 18).rotateX(Math.PI / 2));
  for (let i = 0; i < 20; i += 1) {
    const mat = std(C.gold, { metal: 0.9, rough: 0.25, emissive: 0x6b4300, ei: 0.6, transparent: true });
    const m = new THREE.Mesh(coinGeo, mat);
    m.visible = false;
    m.raycast = noRaycast;
    fxRoot.add(m);
    coins.push({ m, t: 0, live: false, x: 0, y: 0, z: 0 });
  }
  function coin(x, y, z) {
    const c = coins.find((o) => !o.live);
    if (!c) return;
    c.live = true;
    c.t = 0;
    c.x = x;
    c.y = y;
    c.z = z;
    c.m.visible = true;
    c.m.material.opacity = 1;
  }

  // Island micro-impact shake (damped spring around exact origin, never drifts AR anchor).
  // Disabled on pure-SW backends so sub-pixel world translations do not invalidate
  // the 80k-triangle static vertex/layer/shadow caches for 180 ms per explosion.
  let gpuAccel = true;
  const shake = { mag: 0, x: 0, y: 0, z: 0 };
  function setGpuAccel(gpu) {
    gpuAccel = !!gpu;
    if (!gpuAccel && shake.mag > 0) {
      shake.mag = 0;
      shake.x = shake.y = shake.z = 0;
      world.position.set(0, 0, 0);
      world.updateMatrix();
    }
  }
  function addShake(amount) {
    if (!gpuAccel) return;
    shake.mag = Math.min(0.0055, Math.max(shake.mag, amount));
  }

  // Pooled 3D debris chunks for siege cart shatters, boss explosions & meteor impacts.
  const debrisGeo = geo("debris", () => new THREE.DodecahedronGeometry(0.011, 0));
  const debrisPool = [];
  for (let i = 0; i < 28; i += 1) {
    const mat = std(0xffffff, { flat: true, rough: 0.85 });
    const m = new THREE.Mesh(debrisGeo, mat);
    m.visible = false;
    m.raycast = noRaycast;
    fxRoot.add(m);
    debrisPool.push({ m, mat, live: false, t: 0, dur: 0.9, vx: 0, vy: 0, vz: 0, rx: 0, ry: 0, s: 1 });
  }
  function spawnDebris(x, y, z, hex, n = 5, speed = 0.35, scale = 1) {
    const count = Math.max(1, Math.round(n * FX.k));
    for (let i = 0; i < count; i += 1) {
      const d = debrisPool.find((o) => !o.live);
      if (!d) return;
      d.live = true;
      d.t = 0;
      d.dur = rand(0.55, 0.95);
      const a = rand(0, TAU);
      const sp = speed * rand(0.45, 1.15);
      d.vx = Math.cos(a) * sp;
      d.vy = rand(0.22, 0.55) * speed * 2.2;
      d.vz = Math.sin(a) * sp;
      d.rx = rand(-11, 11);
      d.ry = rand(-11, 11);
      d.s = scale * rand(0.65, 1.35);
      d.mat.color.setHex(Array.isArray(hex) ? hex[i % hex.length] : hex);
      d.m.position.set(x + rand(-0.015, 0.015), y + rand(0, 0.02), z + rand(-0.015, 0.015));
      d.m.rotation.set(rand(0, TAU), rand(0, TAU), rand(0, TAU));
      d.m.scale.setScalar(d.s);
      d.m.visible = true;
    }
  }

  // Pooled frost crystal spikes for Frost Nova skill.
  const frostSpikes = [];
  const frostMat = std(0xc8f4ff, { emissive: 0x38b6ff, ei: 1.2, flat: true, transparent: true, opacity: 0.9 });
  for (let i = 0; i < 16; i += 1) {
    const m = new THREE.Mesh(
      geo("crystal", () => new THREE.OctahedronGeometry(1, 0)),
      frostMat,
    );
    m.visible = false;
    m.raycast = noRaycast;
    fxRoot.add(m);
    frostSpikes.push({ m, live: false, t: 0, dur: 1.3, h: 0.06, r: 0.014 });
  }
  function spawnFrostSpikes(x, z, radius) {
    const count = 8;
    for (let i = 0; i < count; i += 1) {
      const f = frostSpikes.find((o) => !o.live) || frostSpikes[i % frostSpikes.length];
      f.live = true;
      f.t = 0;
      f.dur = rand(1.1, 1.55);
      const a = (i / count) * TAU + rand(-0.2, 0.2);
      const rr = radius * rand(0.32, 0.88);
      f.h = rand(0.045, 0.085);
      f.r = f.h * rand(0.24, 0.34);
      f.m.position.set(x + Math.cos(a) * rr, TOP - 0.006, z + Math.sin(a) * rr);
      f.m.rotation.set(Math.sin(a) * rand(0.18, 0.42), a, -Math.cos(a) * rand(0.18, 0.42));
      f.m.scale.set(0.001, 0.001, 0.001);
      f.m.visible = true;
    }
  }

  // Active meteor strikes (falling blazing rock + ground warning rune).
  const meteors = [];
  const meteorGeo = geo("meteor-rock", () =>
    mergeParts(
      [
        P(new THREE.DodecahedronGeometry(0.046, 0), 0x3e2624, [0, 0, 0]),
        P(new THREE.IcosahedronGeometry(0.038, 0), 0xff6a20, [0.008, -0.008, 0.006]),
      ],
      0.22,
    ),
  );
  const meteorWarnGeo = geo("disc", () => new THREE.CircleGeometry(1, 64).rotateX(-Math.PI / 2));

  // ───────────────────────────── towers ─────────────────────────────
  const holoMats = {};
  const holoMat = (hex) =>
    holoMats[hex] ||
    (holoMats[hex] = shaderMat(3, { uColor: col3(hex), uOpacity: { value: 0.44 } }));
  const baseGeo = () =>
    geo("tower-base", () =>
      mergeParts(
        [
          P(new THREE.CylinderGeometry(0.074, 0.084, 0.026, 8), C.stoneDark, [0, 0.013, 0], [0, Math.PI / 8, 0]),
          P(new THREE.CylinderGeometry(0.063, 0.07, 0.022, 8), C.stone, [0, 0.037, 0], [0, Math.PI / 8, 0]),
        ],
        0.12,
      ),
    );
  const trimGeo = geo("trim", () => new THREE.TorusGeometry(0.069, 0.0035, 6, 40).rotateX(Math.PI / 2));
  const stripGeo = geo("strip", () =>
    new THREE.CylinderGeometry(0.0715, 0.0715, 0.004, 8, 1, true).rotateY(Math.PI / 8),
  );
  const bowGeo = geo("bow", () => {
    const arc = Math.PI * 0.82;
    return mergeParts(
      [
        P(
          new THREE.TorusGeometry(0.052, 0.0055, 6, 18, arc).rotateZ(Math.PI / 2 - arc / 2).rotateX(Math.PI / 2),
          C.woodDark,
          [0, 0, 0.016],
        ),
        P(
          new THREE.CylinderGeometry(0.0018, 0.0018, 2 * 0.052 * Math.sin(arc / 2), 4).rotateZ(Math.PI / 2),
          0xf0e6d2,
          [0, 0, 0.016 + 0.052 * Math.cos(arc / 2)],
        ),
        P(new THREE.BoxGeometry(0.008, 0.008, 0.012), C.gold, [0, 0, 0.068]),
      ],
      0.08,
    );
  });
  const boltGeo = geo("bolt", () =>
    mergeParts(
      [
        P(new THREE.CylinderGeometry(0.0024, 0.0024, 0.07, 5).rotateX(Math.PI / 2), C.wood, [0, 0, 0]),
        P(new THREE.ConeGeometry(0.0055, 0.016, 5).rotateX(Math.PI / 2), C.gold, [0, 0, 0.043]),
        P(new THREE.BoxGeometry(0.012, 0.001, 0.012), 0xfff0d0, [0, 0, -0.03], [0, Math.PI / 4, 0]),
        P(new THREE.BoxGeometry(0.001, 0.012, 0.012), 0xfff0d0, [0, 0, -0.03], [0, 0, Math.PI / 4]),
      ],
      0.05,
    ),
  );

  function makeTower(type) {
    const def = TOWERS[type];
    const g2 = new THREE.Group();
    const base = new THREE.Mesh(baseGeo(), M.vcFlat);
    base.castShadow = true;
    base.receiveShadow = true;
    const strip = new THREE.Mesh(stripGeo, glowMat(def.color));
    strip.position.y = 0.031;
    const trim1 = new THREE.Mesh(trimGeo, M.gold);
    trim1.position.y = 0.026;
    const trim2 = new THREE.Mesh(trimGeo, M.gold);
    trim2.position.y = 0.049;
    trim2.scale.setScalar(0.9);
    g2.add(base, strip, trim1, trim2);
    const t = {
      type,
      group: g2,
      level: 1,
      yaw: 0,
      cd: 0.4,
      recoil: 0,
      charge: 0,
      draw: 0,
      windup: 0,
      lv: [trim1, trim2],
      parts: {},
    };
    if (type === "ballista") {
      const col = new THREE.Mesh(
        geo("ballista-col", () =>
          mergeParts(
            [
              P(new THREE.CylinderGeometry(0.03, 0.04, 0.07, 8), C.stone, [0, 0.083, 0]),
              P(new THREE.CylinderGeometry(0.045, 0.038, 0.014, 8), C.stoneDark, [0, 0.125, 0]),
            ],
            0.1,
          ),
        ),
        M.vcFlat,
      );
      col.castShadow = true;
      const head = new THREE.Group();
      head.position.y = 0.132;
      const turn = new THREE.Mesh(
        geo("ballista-turn", () =>
          mergeParts(
            [
              P(new THREE.CylinderGeometry(0.04, 0.042, 0.012, 12), C.wood, [0, 0.006, 0]),
              P(new THREE.BoxGeometry(0.007, 0.034, 0.03), C.woodDark, [0.021, 0.028, 0]),
              P(new THREE.BoxGeometry(0.007, 0.034, 0.03), C.woodDark, [-0.021, 0.028, 0]),
            ],
            0.1,
          ),
        ),
        M.vc,
      );
      turn.castShadow = true;
      const cradle = new THREE.Group();
      cradle.position.y = 0.04;
      cradle.rotation.x = -0.08;
      const stock = new THREE.Mesh(
        geo("ballista-stock", () =>
          mergeParts(
            [
              P(new THREE.BoxGeometry(0.015, 0.014, 0.115), C.wood, [0, 0, 0.008]),
              P(
                new THREE.CylinderGeometry(0.006, 0.006, 0.03, 8).rotateZ(Math.PI / 2),
                C.iron,
                [0, -0.004, -0.04],
              ),
            ],
            0.08,
          ),
        ),
        M.vc,
      );
      stock.castShadow = true;
      const bow = new THREE.Mesh(bowGeo, M.vc);
      bow.castShadow = true;
      const bow2 = new THREE.Mesh(bowGeo, M.vc);
      bow2.position.y = 0.02;
      bow2.scale.setScalar(0.92);
      const bolt = new THREE.Mesh(boltGeo, M.vc);
      bolt.position.set(0, 0.011, 0.024);
      const shields = new THREE.Mesh(
        geo("ballista-shield", () =>
          mergeParts(
            [
              P(new THREE.BoxGeometry(0.005, 0.034, 0.05), C.iron, [0.029, 0.032, 0.004]),
              P(new THREE.BoxGeometry(0.005, 0.034, 0.05), C.iron, [-0.029, 0.032, 0.004]),
              P(new THREE.BoxGeometry(0.006, 0.007, 0.052), C.gold, [0.029, 0.05, 0.004]),
              P(new THREE.BoxGeometry(0.006, 0.007, 0.052), C.gold, [-0.029, 0.05, 0.004]),
            ],
            0.05,
          ),
        ),
        M.vc,
      );
      const crest = new THREE.Mesh(
        geo("ballista-crest", () =>
          mergeParts(
            [
              P(new THREE.ConeGeometry(0.007, 0.034, 5), C.gold, [0.026, 0.068, -0.008], [-0.25, 0, -0.35]),
              P(new THREE.ConeGeometry(0.007, 0.034, 5), C.gold, [-0.026, 0.068, -0.008], [-0.25, 0, 0.35]),
              P(new THREE.OctahedronGeometry(0.011, 0), C.amber, [0, 0.072, -0.018]),
            ],
            0.05,
          ),
        ),
        M.vc,
      );
      const halo3 = new THREE.Mesh(
        geo("ballista-halo3", () => new THREE.TorusGeometry(0.054, 0.0022, 6, 36).rotateX(Math.PI / 2)),
        glowMat(C.amber),
      );
      halo3.position.y = 0.008;
      cradle.add(stock, bow, bow2, bolt);
      head.add(turn, cradle, shields, crest, halo3);
      const flagMat = std(C.amber, { rough: 0.8 });
      flagMat.side = THREE.DoubleSide;
      const banner = new THREE.Group();
      banner.position.set(0.05, 0.05, -0.04);
      const pole = new THREE.Mesh(
        geo("pole", () => new THREE.CylinderGeometry(0.0022, 0.0022, 0.13, 5).translate(0, 0.065, 0)),
        M.iron,
      );
      const flag = new THREE.Mesh(
        geo("flag", () => new THREE.PlaneGeometry(0.045, 0.028, 10, 1).translate(0.0225, 0, 0)),
        flagMat,
      );
      flag.position.y = 0.112;
      banner.add(pole, flag);
      g2.add(col, head, banner);
      t.parts = { head, cradle, stock, bow, bolt, bow2, shields, banner, flag, crest, halo3 };
      t.muzzle = new THREE.Object3D();
      t.muzzle.position.set(0, 0.011, 0.07);
      cradle.add(t.muzzle);
    } else if (type === "prism") {
      const spire = new THREE.Mesh(
        geo("prism-spire", () => {
          const parts = [
            P(new THREE.CylinderGeometry(0.019, 0.034, 0.13, 6), C.stone, [0, 0.112, 0]),
            P(new THREE.CylinderGeometry(0.03, 0.03, 0.01, 6), C.stoneDark, [0, 0.07, 0]),
            P(new THREE.CylinderGeometry(0.026, 0.022, 0.012, 6), C.stoneDark, [0, 0.172, 0]),
          ];
          for (let k = 0; k < 3; k += 1) {
            const a = (k / 3) * TAU;
            parts.push(
              P(
                new THREE.BoxGeometry(0.006, 0.05, 0.008),
                C.stone,
                [Math.cos(a) * 0.024, 0.195, Math.sin(a) * 0.024],
                [Math.sin(a) * 0.4, -a, -Math.cos(a) * 0.4],
              ),
            );
          }
          return mergeParts(parts, 0.12);
        }),
        M.vcFlat,
      );
      spire.castShadow = true;
      const fins = new THREE.Mesh(
        geo("prism-fins", () => {
          const parts = [];
          for (let k = 0; k < 3; k += 1) {
            const a = (k / 3) * TAU + Math.PI / 3;
            parts.push(
              P(
                new THREE.BoxGeometry(0.008, 0.075, 0.016),
                C.gold,
                [Math.cos(a) * 0.044, 0.135, Math.sin(a) * 0.044],
                [0, -a, 0.22],
              ),
            );
            parts.push(
              P(new THREE.OctahedronGeometry(0.009, 0), C.teal, [Math.cos(a) * 0.052, 0.178, Math.sin(a) * 0.052]),
            );
          }
          return mergeParts(parts, 0.06);
        }),
        M.vc,
      );
      const head = new THREE.Group();
      head.position.y = 0.24;
      const gem = new THREE.Mesh(
        geo("crystal", () => new THREE.OctahedronGeometry(1, 0)),
        M.teal,
      );
      gem.scale.set(0.03, 0.05, 0.03);
      gem.castShadow = true;
      const halo = glowSprite(C.teal, 0.14, 0.55);
      const orbit = new THREE.Group();
      for (let k = 0; k < 5; k += 1) {
        const s = new THREE.Mesh(
          geo("crystal", () => new THREE.OctahedronGeometry(1, 0)),
          M.teal,
        );
        s.scale.set(0.006, 0.011, 0.006);
        const a = (k / 5) * TAU;
        s.userData.a = a;
        s.position.set(Math.cos(a) * 0.05, Math.sin(a * 2) * 0.006, Math.sin(a) * 0.05);
        s.visible = k < 2;
        orbit.add(s);
      }
      const ringA = new THREE.Mesh(
        geo("prism-ring", () => new THREE.TorusGeometry(0.045, 0.002, 6, 48)),
        glowMat(C.teal),
      );
      ringA.rotation.x = Math.PI / 2;
      const ringB = new THREE.Mesh(
        geo("prism-ring-b", () => new THREE.TorusGeometry(0.056, 0.0026, 6, 48)),
        M.gold,
      );
      ringB.rotation.set(Math.PI / 3, 0.4, 0);
      const crown3 = new THREE.Mesh(
        geo("prism-crown3", () => new THREE.TorusGeometry(0.022, 0.0022, 6, 32).rotateX(Math.PI / 2)),
        glowMat(0xbfe8ff),
      );
      crown3.position.y = 0.068;
      head.add(gem, halo, orbit, ringA, ringB, crown3);
      g2.add(spire, fins, head);
      t.parts = { head, gem, halo, orbit, ringA, ringB, fins, crown3 };
      t.muzzle = gem;
    } else {
      const bowl = new THREE.Mesh(
        geo("ember-bowl", () => {
          const prof = [
            [0.02, 0.042],
            [0.05, 0.048],
            [0.066, 0.068],
            [0.071, 0.098],
            [0.066, 0.108],
            [0.06, 0.102],
            [0.056, 0.086],
            [0.0, 0.082],
          ].map(([x, y]) => new THREE.Vector2(x, y));
          const parts = [P(new THREE.LatheGeometry(prof, 16), 0x34406a, [0, 0, 0])];
          for (let k = 0; k < 3; k += 1) {
            const a = (k / 3) * TAU + 0.5;
            parts.push(
              P(
                new THREE.BoxGeometry(0.012, 0.03, 0.016),
                0x2c3850,
                [Math.cos(a) * 0.05, 0.052, Math.sin(a) * 0.05],
                [0, -a, 0.3],
              ),
            );
          }
          return mergeParts(parts, 0.1);
        }),
        M.vcFlat,
      );
      bowl.castShadow = true;
      const band = new THREE.Mesh(
        geo("ember-band", () => new THREE.TorusGeometry(0.07, 0.0038, 6, 32).rotateX(Math.PI / 2)),
        M.gold,
      );
      band.position.y = 0.09;
      const armor2 = new THREE.Mesh(
        geo("ember-armor2", () => {
          const parts = [];
          for (let k = 0; k < 4; k += 1) {
            const a = (k / 4) * TAU + Math.PI / 4;
            parts.push(
              P(
                new THREE.BoxGeometry(0.022, 0.032, 0.01),
                C.iron,
                [Math.cos(a) * 0.071, 0.082, Math.sin(a) * 0.071],
                [0, -a + Math.PI / 2, 0],
              ),
            );
            parts.push(
              P(
                new THREE.BoxGeometry(0.014, 0.008, 0.012),
                C.coral,
                [Math.cos(a) * 0.074, 0.094, Math.sin(a) * 0.074],
                [0, -a + Math.PI / 2, 0],
              ),
            );
          }
          return mergeParts(parts, 0.06);
        }),
        M.vc,
      );
      const molten = new THREE.Mesh(
        geo("molten", () => new THREE.SphereGeometry(0.058, 16, 6, 0, TAU, 0, Math.PI / 2)),
        M.molten,
      );
      molten.scale.y = 0.32;
      molten.position.y = 0.088;
      const heat = glowSprite(C.coral, 0.16, 0.6);
      heat.position.y = 0.11;
      const head = new THREE.Group();
      head.position.y = 0.098;
      const barrel = new THREE.Group();
      barrel.rotation.x = 0.62;
      const tube = new THREE.Mesh(
        geo("ember-tube", () =>
          mergeParts(
            [
              P(new THREE.CylinderGeometry(0.016, 0.021, 0.075, 12), C.iron, [0, 0.0375, 0]),
              P(new THREE.TorusGeometry(0.017, 0.004, 6, 16).rotateX(Math.PI / 2), C.gold, [0, 0.074, 0]),
              P(new THREE.TorusGeometry(0.021, 0.0035, 6, 16).rotateX(Math.PI / 2), 0x6a6470, [0, 0.012, 0]),
            ],
            0.06,
          ),
        ),
        M.vc,
      );
      tube.castShadow = true;
      const tube2 = tube.clone();
      tube2.position.x = 0.03;
      tube2.scale.setScalar(0.88);
      const visor3 = new THREE.Mesh(
        geo("ember-visor3", () =>
          mergeParts(
            [
              P(new THREE.BoxGeometry(0.054, 0.026, 0.008), C.gold, [0, 0.038, 0.028], [-0.25, 0, 0]),
              P(new THREE.ConeGeometry(0.008, 0.028, 4), C.gold, [0.028, 0.055, 0.022], [-0.2, 0, -0.4]),
              P(new THREE.ConeGeometry(0.008, 0.028, 4), C.gold, [-0.028, 0.055, 0.022], [-0.2, 0, 0.4]),
            ],
            0.06,
          ),
        ),
        M.vc,
      );
      barrel.add(tube, tube2, visor3);
      head.add(barrel);
      g2.add(bowl, band, armor2, molten, heat, head);
      t.parts = { head, barrel, tube, tube2, molten, heat, armor2, visor3 };
      t.muzzle = new THREE.Object3D();
      t.muzzle.position.set(0, 0.08, 0);
      barrel.add(t.muzzle);
    }
    const animTower = new Set([
      g2,
      t.parts.head, t.parts.flag, t.parts.stock, t.parts.cradle, t.parts.bolt,
      t.parts.bow, t.parts.bow2, t.parts.halo3, t.parts.gem, t.parts.orbit,
      t.parts.ringA, t.parts.ringB, t.parts.halo, t.parts.barrel, t.parts.heat,
    ]);
    g2.traverse((o) => {
      if (o.isMesh && o.material !== M.hidden) o.castShadow = o.castShadow || false;
      if (!animTower.has(o)) {
        o.matrixAutoUpdate = false;
        o.updateMatrix();
      }
    });
    applyLevel(t);
    return t;
  }
  function applyLevel(t) {
    const lv = t.level;
    t.lv[0].visible = lv >= 2;
    t.lv[1].visible = lv >= 3;
    if (t.type === "ballista") {
      t.parts.shields.visible = lv >= 2;
      t.parts.banner.visible = lv >= 2;
      t.parts.bow2.visible = lv >= 3;
      t.parts.crest.visible = lv >= 3;
      t.parts.halo3.visible = lv >= 3;
    } else if (t.type === "prism") {
      t.parts.orbit.children.forEach((s, i) => {
        s.visible = i < lv + 1 + (lv === 3 ? 1 : 0);
      });
      t.parts.ringA.visible = lv >= 2;
      t.parts.fins.visible = lv >= 2;
      t.parts.ringB.visible = lv >= 3;
      t.parts.crown3.visible = lv >= 3;
    } else {
      t.parts.armor2.visible = lv >= 2;
      t.parts.tube2.visible = lv >= 3;
      t.parts.visor3.visible = lv >= 3;
      t.parts.tube.position.x = lv >= 3 ? -0.017 : 0;
      t.parts.tube2.position.x = 0.019;
      t.parts.tube.updateMatrix();
      t.parts.tube2.updateMatrix();
    }
    t.baseScale = 1 + (lv - 1) * 0.09;
  }

  const ghosts = {};
  function ghostFor(type) {
    if (ghosts[type]) return ghosts[type];
    const t = makeTower(type);
    const mat = holoMat(TOWERS[type].color);
    t.group.traverse((o) => {
      if (o.isMesh) {
        o.material = mat;
        o.castShadow = false;
        o.raycast = noRaycast;
      }
      if (o.isSprite) o.visible = false;
    });
    t.group.visible = false;
    world.add(t.group);
    ghosts[type] = t;
    return t;
  }

  // ───────────────────────────── enemies ─────────────────────────────
  // Red-team minions: melee soldier, hooded assassin, siege cart, bat spirit, and the Tyrant.
  const BONE = 0xeadbb5;
  const STEEL = 0xdfe6ef;
  const enemyGeo = {
    soldier: () =>
      geo("e-soldier", () =>
        mergeParts(
          [
            P(new THREE.CylinderGeometry(0.016, 0.019, 0.03, 8), C.red, [0, 0.041, 0]),
            P(new THREE.CylinderGeometry(0.0195, 0.0195, 0.005, 8), C.gold, [0, 0.028, 0]),
            P(new THREE.SphereGeometry(0.009, 8, 6), 0x8e1f2c, [0.019, 0.054, 0]),
            P(new THREE.SphereGeometry(0.009, 8, 6), 0x8e1f2c, [-0.019, 0.054, 0]),
            P(new THREE.SphereGeometry(0.012, 10, 8), 0xe0b090, [0, 0.067, 0]),
            P(new THREE.SphereGeometry(0.0135, 10, 6, 0, TAU, 0, Math.PI * 0.55), C.red, [0, 0.068, 0]),
            P(new THREE.BoxGeometry(0.003, 0.012, 0.022), C.gold, [0, 0.083, -0.002]),
            P(new THREE.BoxGeometry(0.02, 0.003, 0.004), 0x2a1a20, [0, 0.066, 0.011]),
            P(
              new THREE.CylinderGeometry(0.017, 0.017, 0.004, 14).rotateZ(Math.PI / 2),
              C.red,
              [0.025, 0.045, 0.006],
            ),
            P(new THREE.TorusGeometry(0.016, 0.0018, 4, 14).rotateY(Math.PI / 2), C.gold, [0.0275, 0.045, 0.006]),
            P(new THREE.SphereGeometry(0.0045, 6, 4), C.gold, [0.028, 0.045, 0.006]),
            P(new THREE.BoxGeometry(0.0035, 0.005, 0.036), STEEL, [-0.023, 0.04, 0.02]),
            P(new THREE.BoxGeometry(0.012, 0.004, 0.004), C.gold, [-0.023, 0.04, 0.002]),
          ],
          0.06,
        ),
      ),
    soldierLeg: () =>
      geo("e-soldier-leg", () =>
        mergeParts(
          [P(new THREE.BoxGeometry(0.009, 0.026, 0.01).translate(0, -0.013, 0), 0x3a2230, [0, 0, 0])],
          0.05,
        ),
      ),
    assassin: () =>
      geo("e-assassin", () =>
        mergeParts(
          [
            P(new THREE.CylinderGeometry(0.011, 0.012, 0.03, 8), 0x2a1420, [0, 0.038, 0]),
            P(new THREE.ConeGeometry(0.022, 0.046, 10, 1, true), 0x5a1f3a, [0, 0.042, -0.002]),
            P(new THREE.CylinderGeometry(0.0125, 0.0125, 0.004, 10), C.gold, [0, 0.03, 0]),
            P(new THREE.SphereGeometry(0.0135, 10, 8), 0x6a2244, [0, 0.066, -0.001]),
            P(new THREE.ConeGeometry(0.008, 0.016, 6).rotateX(-0.5), 0x6a2244, [0, 0.078, -0.008]),
            P(new THREE.SphereGeometry(0.0095, 8, 6), 0x120a10, [0, 0.064, 0.006]),
            P(new THREE.BoxGeometry(0.0028, 0.003, 0.028), STEEL, [0.019, 0.04, 0.018], [0.1, 0.2, 0]),
            P(new THREE.BoxGeometry(0.0028, 0.003, 0.028), STEEL, [-0.019, 0.04, 0.018], [0.1, -0.2, 0]),
          ],
          0.06,
        ),
      ),
    scarf: () =>
      geo("e-scarf", () =>
        mergeParts(
          [
            P(
              new THREE.ConeGeometry(0.0065, 0.04, 5).rotateX(-Math.PI / 2).translate(0, 0, -0.02),
              C.red,
              [0, 0, 0],
            ),
          ],
          0.05,
        ),
      ),
    cart: () =>
      geo("e-cart", () => {
        const parts = [
          P(new THREE.BoxGeometry(0.05, 0.016, 0.07), C.wood, [0, 0.03, 0]),
          P(new THREE.BoxGeometry(0.054, 0.026, 0.05), C.red, [0, 0.05, -0.004]),
          P(new THREE.BoxGeometry(0.056, 0.004, 0.052), C.gold, [0, 0.064, -0.004]),
          P(new THREE.BoxGeometry(0.04, 0.012, 0.032), 0x8e1f2c, [0, 0.07, -0.008]),
          P(new THREE.CylinderGeometry(0.0085, 0.011, 0.054, 10).rotateX(Math.PI / 2), C.iron, [0, 0.074, 0.02]),
          P(new THREE.TorusGeometry(0.0095, 0.0025, 6, 14), C.gold, [0, 0.074, 0.047]),
          P(new THREE.CylinderGeometry(0.0015, 0.0015, 0.05, 4), C.woodDark, [-0.02, 0.09, -0.028]),
          P(new THREE.BoxGeometry(0.0015, 0.016, 0.022), C.red, [-0.02, 0.105, -0.017]),
        ];
        for (let k = 0; k < 3; k += 1) {
          parts.push(
            P(new THREE.ConeGeometry(0.005, 0.018, 5).rotateX(Math.PI / 2), BONE, [(k - 1) * 0.016, 0.03, 0.043]),
          );
        }
        return mergeParts(parts, 0.08);
      }),
    wheel: () =>
      geo("e-wheel", () =>
        mergeParts(
          [
            P(new THREE.CylinderGeometry(0.014, 0.014, 0.008, 12).rotateZ(Math.PI / 2), 0x4a3020, [0, 0, 0]),
            P(new THREE.CylinderGeometry(0.005, 0.005, 0.01, 8).rotateZ(Math.PI / 2), C.gold, [0, 0, 0]),
            P(new THREE.BoxGeometry(0.009, 0.024, 0.003), 0x6a4a30, [0, 0, 0]),
            P(new THREE.BoxGeometry(0.009, 0.003, 0.024), 0x6a4a30, [0, 0, 0]),
          ],
          0.06,
        ),
      ),
    bat: () =>
      geo("e-bat", () =>
        mergeParts(
          [
            P(new THREE.SphereGeometry(0.014, 12, 10), 0x7a2a4a, [0, 0, 0], [0, 0, 0], [1, 0.95, 1.1]),
            P(new THREE.SphereGeometry(0.009, 10, 8), 0xc0607a, [0, -0.005, 0.007]),
            P(new THREE.ConeGeometry(0.0045, 0.014, 5), 0x7a2a4a, [0.007, 0.015, 0], [0, 0, -0.25]),
            P(new THREE.ConeGeometry(0.0045, 0.014, 5), 0x7a2a4a, [-0.007, 0.015, 0], [0, 0, 0.25]),
            P(new THREE.ConeGeometry(0.0015, 0.005, 4).rotateX(Math.PI), 0xffffff, [0.003, -0.006, 0.0125]),
            P(new THREE.ConeGeometry(0.0015, 0.005, 4).rotateX(Math.PI), 0xffffff, [-0.003, -0.006, 0.0125]),
          ],
          0.04,
        ),
      ),
    wing: () =>
      geo("e-wing", () => {
        const s = new THREE.Shape();
        s.moveTo(0, 0.006);
        s.quadraticCurveTo(0.026, 0.022, 0.05, 0.012);
        s.lineTo(0.042, -0.002);
        s.quadraticCurveTo(0.036, 0.002, 0.032, -0.008);
        s.quadraticCurveTo(0.024, -0.002, 0.018, -0.01);
        s.quadraticCurveTo(0.01, -0.004, 0, -0.006);
        s.closePath();
        return new THREE.ShapeGeometry(s, 6).rotateX(-Math.PI / 2 + 0.25);
      }),
    tyrant: () =>
      geo("e-tyrant", () =>
        mergeParts(
          [
            P(new THREE.BoxGeometry(0.06, 0.055, 0.046), 0x3b2a4a, [0, 0.07, 0], [0.12, 0, 0]),
            P(new THREE.BoxGeometry(0.046, 0.03, 0.01), 0x5a4272, [0, 0.074, 0.025], [0.12, 0, 0]),
            P(new THREE.BoxGeometry(0.07, 0.016, 0.05), 0x2c2038, [0, 0.096, 0]),
            P(new THREE.BoxGeometry(0.03, 0.024, 0.03), 0x46345a, [0, 0.112, 0.014]),
            P(new THREE.BoxGeometry(0.027, 0.008, 0.022), 0x2c2038, [0, 0.099, 0.022]),
            P(new THREE.ConeGeometry(0.0055, 0.032, 6), BONE, [0.017, 0.132, 0.01], [-0.35, 0, -0.6]),
            P(new THREE.ConeGeometry(0.0055, 0.032, 6), BONE, [-0.017, 0.132, 0.01], [-0.35, 0, 0.6]),
            P(new THREE.ConeGeometry(0.006, 0.022, 5), BONE, [0.034, 0.11, -0.004], [0, 0, -0.45]),
            P(new THREE.ConeGeometry(0.006, 0.022, 5), BONE, [-0.034, 0.11, -0.004], [0, 0, 0.45]),
            P(new THREE.ConeGeometry(0.0022, 0.007, 4).rotateX(Math.PI), 0xffffff, [0.008, 0.094, 0.031]),
            P(new THREE.ConeGeometry(0.0022, 0.007, 4).rotateX(Math.PI), 0xffffff, [-0.008, 0.094, 0.031]),
          ],
          0.1,
        ),
      ),
    tyrantArm: () =>
      geo("e-tyrant-arm", () =>
        mergeParts(
          [
            P(new THREE.BoxGeometry(0.022, 0.052, 0.024).translate(0, -0.024, 0), 0x3b2a4a, [0, 0, 0]),
            P(new THREE.BoxGeometry(0.026, 0.014, 0.028), 0x2c2038, [0, -0.004, 0]),
            P(new THREE.ConeGeometry(0.003, 0.012, 4).rotateX(Math.PI), BONE, [0.007, -0.055, 0.008]),
            P(new THREE.ConeGeometry(0.003, 0.012, 4).rotateX(Math.PI), BONE, [-0.007, -0.055, 0.008]),
            P(new THREE.ConeGeometry(0.003, 0.012, 4).rotateX(Math.PI), BONE, [0, -0.055, -0.006]),
          ],
          0.1,
        ),
      ),
    tyrantLeg: () =>
      geo("e-tyrant-leg", () =>
        mergeParts(
          [P(new THREE.BoxGeometry(0.022, 0.034, 0.026).translate(0, -0.017, 0), 0x2c2038, [0, 0, 0])],
          0.1,
        ),
      ),
  };
  const wingMat = std(0x5a1a34, { emissive: 0x3a0818, ei: 0.4 });
  wingMat.side = THREE.DoubleSide;
  const enemies = [];
  const dying = [];
  const enemyPool = { grub: [], runner: [], bulwark: [], wisp: [], colossus: [] };

  // Instanced billboarded HP bars (bg + white damage trail + live fill = 3 draw calls total for all enemies).
  const HP_MAX = 64;
  const hpPlaneGeo = geo("hp-plane", () => new THREE.PlaneGeometry(1, 1));
  const hpBgInst = new THREE.InstancedMesh(
    hpPlaneGeo,
    basic(0x14080c, { transparent: true, opacity: 0.82, depthWrite: false }),
    HP_MAX,
  );
  const hpTrailInst = new THREE.InstancedMesh(
    hpPlaneGeo,
    basic(0xfff1d6, { transparent: true, opacity: 0.88, depthWrite: false }),
    HP_MAX,
  );
  const hpFillInst = new THREE.InstancedMesh(
    hpPlaneGeo,
    basic(0xffffff, { transparent: true, opacity: 0.96, depthWrite: false }),
    HP_MAX,
  );
  [hpBgInst, hpTrailInst, hpFillInst].forEach((inst, idx) => {
    inst.count = 0;
    inst.frustumCulled = false;
    inst.raycast = noRaycast;
    inst.renderOrder = 7 + idx;
    fxRoot.add(inst);
  });
  hpFillInst.setColorAt(0, _c.setHex(0xff4048));
  const _hpQ = new THREE.Quaternion();
  const _hpWorldQ = new THREE.Quaternion();
  const _hpRight = new THREE.Vector3();
  const _hpFwd = new THREE.Vector3();
  const _hpPos = new THREE.Vector3();
  const _hpScl = new THREE.Vector3();
  const _hpMat = new THREE.Matrix4();
  function syncHpBars(camObj) {
    if (!camObj) return;
    if (game.intro >= 1.85 && shake.mag === 0) {
      _hpQ.copy(camObj.quaternion);
    } else {
      world.getWorldQuaternion(_hpWorldQ).invert();
      camObj.getWorldQuaternion(_hpQ).premultiply(_hpWorldQ);
    }
    const qx = _hpQ.x, qy = _hpQ.y, qz = _hpQ.z, qw = _hpQ.w;
    const x2 = qx + qx, y2 = qy + qy, z2 = qz + qz;
    const xx = qx * x2, xy = qx * y2, xz = qx * z2;
    const yy = qy * y2, yz = qy * z2, zz = qz * z2;
    const wx = qw * x2, wy = qw * y2, wz = qw * z2;
    const r0 = 1 - (yy + zz), r1 = xy + wz, r2 = xz - wy;
    const u0 = xy - wz,       u1 = 1 - (xx + zz), u2 = yz + wx;
    const f0 = xz + wy,       f1 = yz - wx,       f2 = 1 - (xx + yy);
    const bgArr = hpBgInst.instanceMatrix.array;
    const trArr = hpTrailInst.instanceMatrix.array;
    const flArr = hpFillInst.instanceMatrix.array;
    let idx = 0;
    for (let i = 0; i < enemies.length && idx < HP_MAX; i += 1) {
      const e = enemies[i];
      if (e.dead) continue;
      const ratio = clamp(e.hp / e.maxHp, 0, 1);
      const trail = clamp(e.hpTrail / e.maxHp, ratio, 1);
      if (ratio >= 0.999 && trail >= 0.999) continue;
      const w = e.def.boss ? 0.13 : 0.062;
      const h = e.def.boss ? 0.011 : 0.0085;
      const px = e.root.position.x;
      const py = e.root.position.y + e.def.bar;
      const pz = e.root.position.z;
      const o = idx * 16;
      // Background
      const bw = w + 0.006, bh = h + 0.004;
      bgArr[o] = r0 * bw; bgArr[o + 1] = r1 * bw; bgArr[o + 2] = r2 * bw; bgArr[o + 3] = 0;
      bgArr[o + 4] = u0 * bh; bgArr[o + 5] = u1 * bh; bgArr[o + 6] = u2 * bh; bgArr[o + 7] = 0;
      bgArr[o + 8] = f0; bgArr[o + 9] = f1; bgArr[o + 10] = f2; bgArr[o + 11] = 0;
      bgArr[o + 12] = px; bgArr[o + 13] = py; bgArr[o + 14] = pz; bgArr[o + 15] = 1;
      // White delayed damage trail
      const tw = Math.max(0.001, w * trail);
      const tShift = -(w - tw) * 0.5;
      trArr[o] = r0 * tw; trArr[o + 1] = r1 * tw; trArr[o + 2] = r2 * tw; trArr[o + 3] = 0;
      trArr[o + 4] = u0 * h; trArr[o + 5] = u1 * h; trArr[o + 6] = u2 * h; trArr[o + 7] = 0;
      trArr[o + 8] = f0; trArr[o + 9] = f1; trArr[o + 10] = f2; trArr[o + 11] = 0;
      trArr[o + 12] = px + r0 * tShift + f0 * 0.0006;
      trArr[o + 13] = py + r1 * tShift + f1 * 0.0006;
      trArr[o + 14] = pz + r2 * tShift + f2 * 0.0006;
      trArr[o + 15] = 1;
      // Live HP fill
      const fw = Math.max(0.001, w * ratio);
      const fShift = -(w - fw) * 0.5;
      flArr[o] = r0 * fw; flArr[o + 1] = r1 * fw; flArr[o + 2] = r2 * fw; flArr[o + 3] = 0;
      flArr[o + 4] = u0 * h; flArr[o + 5] = u1 * h; flArr[o + 6] = u2 * h; flArr[o + 7] = 0;
      flArr[o + 8] = f0; flArr[o + 9] = f1; flArr[o + 10] = f2; flArr[o + 11] = 0;
      flArr[o + 12] = px + r0 * fShift + f0 * 0.0012;
      flArr[o + 13] = py + r1 * fShift + f1 * 0.0012;
      flArr[o + 14] = pz + r2 * fShift + f2 * 0.0012;
      flArr[o + 15] = 1;
      const fillHex = e.slowT > 0 ? 0x6ce0ff : ratio > 0.35 ? 0xff4048 : 0xff9a3a;
      hpFillInst.setColorAt(idx, hexColor(fillHex));
      idx += 1;
    }
    hpBgInst.count = idx;
    hpTrailInst.count = idx;
    hpFillInst.count = idx;
    if (idx > 0) {
      hpBgInst.instanceMatrix.needsUpdate = true;
      hpTrailInst.instanceMatrix.needsUpdate = true;
      hpFillInst.instanceMatrix.needsUpdate = true;
      if (hpFillInst.instanceColor) hpFillInst.instanceColor.needsUpdate = true;
    }
  }

  function resetEnemyState(e, wave) {
    const def = e.def;
    e.hp = def.hp * (def.boss ? 1 : hpScale(wave));
    e.maxHp = e.hp;
    e.hpTrail = e.hp;
    e.hpTrailHold = 0;
    e.dist = 0;
    e.speed = def.speed * rand(0.95, 1.05);
    e.lane = rand(-0.028, 0.028);
    e.phase = rand(0, TAU);
    e.flash = 0;
    e.hitSquash = 0;
    e.stagger = 0;
    e.hop = 0;
    e.burn = 0;
    e.burnDps = 0;
    e.slow = 1;
    e.slowT = 0;
    e.siege = false;
    e.siegeCd = 0.65;
    e.siegeSwing = 0;
    e.yaw = 0;
    e.spawnT = 0;
    e.deathT = 0;
    e.deathDur = 0.38;
    e.deathStage = 0;
    e.dead = false;
    e.trailT = 0;
    e.lastStep = -1;
    e.root.rotation.set(0, 0, 0);
    e.root.scale.setScalar(0.01);
    e.body.position.set(0, 0, 0);
    e.body.rotation.set(0, 0, 0);
    e.body.scale.setScalar(def.scale);
    e.mat.emissive.setHex(0x000000);
    e.mat.emissiveIntensity = 0;
    for (const l of e.limbs) l.rotation.set(0, 0, 0);
    return e;
  }

  function makeEnemy(kind, wave) {
    const def = ENEMIES[kind];
    const pooled = enemyPool[kind]?.pop();
    if (pooled) return resetEnemyState(pooled, wave);
    const e = {
      kind,
      def,
      root: new THREE.Group(),
      body: new THREE.Group(),
      mat: M.vc.clone(),
      limbs: [],
      fly: !!def.fly,
    };
    e.mat.emissive = new THREE.Color(0x000000);
    e.mat.emissiveIntensity = 0;
    e.root.add(e.body);
    const add = (g2, mat = e.mat, pos = [0, 0, 0], castShadow = false) => {
      const m = new THREE.Mesh(g2, mat);
      m.position.set(pos[0], pos[1], pos[2]);
      m.castShadow = castShadow;
      m.raycast = noRaycast;
      return m;
    };
    if (kind === "grub") {
      e.body.add(add(enemyGeo.soldier(), e.mat, [0, 0, 0], true));
      [1, -1].forEach((side) => {
        const leg = add(enemyGeo.soldierLeg(), e.mat, [side * 0.0075, 0.026, 0], false);
        leg.userData = { side, i: 0 };
        e.body.add(leg);
        e.limbs.push(leg);
      });
    } else if (kind === "runner") {
      e.body.add(add(enemyGeo.assassin(), e.mat, [0, 0, 0], true));
      const tail = add(enemyGeo.scarf(), e.mat, [0, 0.058, -0.01], false);
      tail.rotation.x = -0.35;
      e.body.add(tail);
      e.tail = tail;
      [1, -1].forEach((side) => {
        const leg = add(enemyGeo.soldierLeg(), e.mat, [side * 0.0065, 0.024, 0], false);
        leg.scale.set(0.8, 0.92, 0.8);
        e.body.add(leg);
        e.limbs.push(leg);
      });
      e.body.add(
        add(
          geo("runner-eyes", () =>
            mergeParts(
              [
                P(new THREE.SphereGeometry(0.0026, 6, 4), 0xffffff, [0.0038, 0.066, 0.0145]),
                P(new THREE.SphereGeometry(0.0026, 6, 4), 0xffffff, [-0.0038, 0.066, 0.0145]),
              ],
              0,
            ),
          ),
          M.eyeRed,
          [0, 0, 0],
          false,
        ),
      );
    } else if (kind === "bulwark") {
      e.body.add(add(enemyGeo.cart(), e.mat, [0, 0, 0], true));
      [
        [0.03, 0.022],
        [-0.03, 0.022],
        [0.03, -0.022],
        [-0.03, -0.022],
      ].forEach(([x, z]) => {
        const w = add(enemyGeo.wheel(), e.mat, [x, 0.014, z], false);
        w.userData = { wheel: true };
        e.body.add(w);
        e.limbs.push(w);
      });
    } else if (kind === "colossus") {
      e.body.add(add(enemyGeo.tyrant(), e.mat, [0, 0, 0], true));
      [
        [0.044, 0.092],
        [-0.044, 0.092],
      ].forEach(([x, y], i) => {
        const arm = add(enemyGeo.tyrantArm(), e.mat, [x, y, 0], true);
        arm.userData = { arm: true, i };
        e.body.add(arm);
        e.limbs.push(arm);
      });
      [
        [0.015, 0.042],
        [-0.015, 0.042],
      ].forEach(([x, y], i) => {
        const leg = add(enemyGeo.tyrantLeg(), e.mat, [x, y, 0], false);
        leg.userData = { leg: true, i };
        e.body.add(leg);
        e.limbs.push(leg);
      });
      e.body.add(
        add(
          geo("tyrant-eyes", () =>
            mergeParts(
              [
                P(new THREE.BoxGeometry(0.007, 0.0035, 0.003), 0xffffff, [0.008, 0.115, 0.03], [0, 0, -0.3]),
                P(new THREE.BoxGeometry(0.007, 0.0035, 0.003), 0xffffff, [-0.008, 0.115, 0.03], [0, 0, 0.3]),
              ],
              0,
            ),
          ),
          M.eyeRed,
          [0, 0, 0],
          false,
        ),
      );
      e.body.add(
        add(
          geo("tyrant-crystals", () => {
            const parts = [
              P(new THREE.OctahedronGeometry(1, 0), 0xffffff, [0, 0.074, 0.032], [0, 0, 0], [0.007, 0.011, 0.004]),
            ];
            for (let k = 0; k < 5; k += 1) {
              parts.push(
                P(
                  new THREE.OctahedronGeometry(1, 0),
                  0xffffff,
                  [(k - 2) * 0.01, 0.1 + (k === 2 ? 0.006 : 0), -0.026],
                  [-0.5, 0, (k - 2) * -0.25],
                  [0.004, 0.014 + (k === 2 ? 0.006 : 0), 0.004],
                ),
              );
            }
            return mergeParts(parts, 0);
          }),
          M.rose,
          [0, 0, 0],
          false,
        ),
      );
      const aura = glowSprite(C.rose, 0.2, 0.35);
      aura.position.y = 0.08;
      e.body.add(aura);
    } else if (kind === "wisp") {
      e.body.add(add(enemyGeo.bat(), e.mat, [0, 0, 0], true));
      e.wings = [1, -1].map((side) => {
        const w = add(enemyGeo.wing(), wingMat, [side * 0.009, 0.002, -0.002], false);
        w.scale.x = side;
        e.body.add(w);
        return w;
      });
      e.body.add(
        add(
          geo("wisp-eyes", () =>
            mergeParts(
              [
                P(new THREE.SphereGeometry(0.0026, 6, 4), 0xffffff, [0.005, 0.004, 0.0125]),
                P(new THREE.SphereGeometry(0.0026, 6, 4), 0xffffff, [-0.005, 0.004, 0.0125]),
              ],
              0,
            ),
          ),
          M.eyeRed,
          [0, 0, 0],
          false,
        ),
      );
      e.body.add(glowSprite(C.rose, 0.09, 0.5));
    }
    const animEnemy = new Set([e.root, e.body, ...(e.limbs || []), ...(e.wings || []), e.tail]);
    e.root.traverse((o) => {
      if (!animEnemy.has(o)) {
        o.matrixAutoUpdate = false;
        o.updateMatrix();
      }
    });
    return resetEnemyState(e, wave);
  }
  function releaseEnemy(e) {
    world.remove(e.root);
    const pool = enemyPool[e.kind];
    if (pool && pool.length < 24) pool.push(e);
    else {
      try {
        e.mat.dispose();
      } catch {
        /* ignore */
      }
    }
  }

  // ───────────────────────────── game ─────────────────────────────
  const SKILLS = {
    meteor: { name: "天降陨石", cd: 22, r: 0.24, color: 0xff6a28 },
    frost: { name: "霜冻新星", cd: 16, r: 0.3, color: 0x5ce0ff },
  };
  const game = {
    state: "title",
    gold: 260,
    lives: 20,
    wave: 0,
    kills: 0,
    score: 0,
    speed: 1,
    paused: false,
    build: "ballista",
    countdown: 0,
    countdownMax: 1,
    queue: [],
    clock: 0,
    waveTotal: 0,
    waveDone: 0,
    combo: 0,
    comboT: 0,
    comboMaxT: 2.4,
    lastTier: 0,
    lastBannerAt: -10,
    slowMo: 0,
    skills: { meteor: 0, frost: 0 },
    armedSkill: null,
    boss: null,
    selPad: null,
    focus: null,
    time: 0,
    intro: 0,
    quality: "4k",
    endT: 0,
    matchT: 0,
    firstBlood: false,
    warned: false,
  };
  const towers = [];
  const projectiles = [];

  function towerStat(t, key) {
    return TOWERS[t.type][key][t.level - 1];
  }
  function investOf(t) {
    const def = TOWERS[t.type];
    let s = def.cost;
    for (let i = 0; i < t.level - 1; i += 1) s += def.up[i];
    return s;
  }

  function selectPad(pad) {
    game.armedSkill = null;
    game.selPad = pad;
    game.focus = null;
  }
  function clearSel() {
    game.selPad = null;
    game.focus = null;
  }
  const padTop = (pad) => _v2.set(pad.x, TOP + 0.03, pad.z).clone();

  function castMeteor(x, z) {
    const r = SKILLS.meteor.r;
    const warn = new THREE.Mesh(
      meteorWarnGeo,
      shaderMat(
        runeFrag,
        { uColor: col3(SKILLS.meteor.color), uGlow: { value: 1.2 }, uSpin: { value: 0.55 } },
        { additive: true },
      ),
    );
    warn.scale.setScalar(r);
    warn.position.set(x, TOP + 0.009, z);
    warn.raycast = noRaycast;
    fxRoot.add(warn);
    const rock = new THREE.Mesh(meteorGeo, M.vcFlat);
    rock.raycast = noRaycast;
    const halo = glowSprite(0xff7a28, 0.22, 0.95);
    rock.add(halo);
    const start = new THREE.Vector3(x - 0.18, TOP + 1.12, z - 0.14);
    const end = new THREE.Vector3(x, TOP + 0.015, z);
    rock.position.copy(start);
    fxRoot.add(rock);
    meteors.push({ rock, warn, start, end, t: 0, dur: 0.42, r });
  }
  function impactMeteor(m) {
    const { end, r } = m;
    const baseDmg = 160 + game.wave * 18;
    const burnDps = 14 + game.wave * 2;
    flash(end.x, end.y + 0.04, end.z, 0xffa850, r * 3.0, 0.28);
    pillar(end.x, TOP + 0.01, end.z, 0xff6a28);
    shock(end.x, TOP + 0.008, end.z, 0xff6a28, r * 1.3, 0.58, 0.68);
    shock(end.x, TOP + 0.01, end.z, 0xffe6a8, r * 0.85, 0.36, 0.58);
    burst(end.x, end.y + 0.03, end.z, 0xff9a38, 48, 0.55, 0.024, 0.85, 1.1, 0.65);
    burst(end.x, end.y + 0.03, end.z, 0xfff0c0, 18, 0.32, 0.014, 0.45, 0.5, 0.9);
    puff(end.x, end.y + 0.02, end.z, 0x42323a, 16, 0.08, 1.35, 0.07, 0.08, 0.62);
    spawnDebris(end.x, end.y + 0.02, end.z, [0x4a2c24, 0xff6a28, 0x6e5a4e], 6, 0.48, 1.15);
    addShake(0.0045);

    let hitCount = 0;
    enemies.slice().forEach((e) => {
      const d = Math.hypot(e.root.position.x - end.x, e.root.position.z - end.z);
      if (d <= r) {
        hitCount += 1;
        const falloff = 1 - (d / r) * 0.35;
        damage(e, baseDmg * falloff, "meteor");
        if (!e.dead) {
          e.burn = Math.max(e.burn, 3.5);
          e.burnDps = Math.max(e.burnDps, burnDps);
          if (!e.def.boss) {
            e.dist = Math.max(0, e.dist - 0.065 * falloff);
            e.stagger = Math.max(e.stagger, 0.24);
            e.hop = Math.max(e.hop, 0.95);
          }
        }
      }
    });
    if (hitCount > 0) label(`−${Math.round(baseDmg)}`, end.x, TOP + 0.22, end.z, 0xff8a3a, 1.05);
  }
  function castFrost(x, z) {
    const r = SKILLS.frost.r;
    const pos = _v2.set(x, TOP + 0.02, z).clone();
    const dmg = 30 + game.wave * 4;
    shock(x, TOP + 0.008, z, 0x5ce0ff, r * 1.12, 0.6, 0.72);
    shock(x, TOP + 0.01, z, 0xe8fbff, r * 0.68, 0.4, 0.64);
    flash(x, TOP + 0.04, z, 0xa8f2ff, r * 2.0, 0.22);
    burst(x, TOP + 0.03, z, 0x7ce6ff, 34, 0.42, 0.018, 0.75, 0.35, 0.45);
    puff(x, TOP + 0.02, z, 0xd8f6ff, 12, 0.07, 1.15, 0.08, 0.05, 0.48);
    spawnFrostSpikes(x, z, r);
    addShake(0.0018);

    enemies.slice().forEach((e) => {
      const d = Math.hypot(e.root.position.x - x, e.root.position.z - z);
      if (d <= r) {
        damage(e, dmg, "frost");
        if (!e.dead) {
          e.slowT = Math.max(e.slowT, 4.5);
          e.slow = Math.min(e.slow, e.def.boss ? 0.6 : 0.35);
        }
      }
    });
  }
  function castSkill(key, x, z) {
    const def = SKILLS[key];
    if (!def || game.skills[key] > 0) return false;
    game.skills[key] = def.cd;
    game.armedSkill = null;
    if (key === "meteor") castMeteor(x, z);
    else if (key === "frost") castFrost(x, z);
    return true;
  }

  function build(pad, type) {
    if (!pad || pad.tower || game.state === "won" || game.state === "lost" || game.state === "title") return false;
    const def = TOWERS[type];
    game.build = type;
    if (game.gold < def.cost) {
      toast("金币不足");
      return false;
    }
    game.gold -= def.cost;

    const t = makeTower(type);
    t.pad = pad;
    t.x = pad.x;
    t.z = pad.z;
    t.group.position.set(pad.x, TOP + 0.02, pad.z);
    t.group.scale.setScalar(0.001);
    t.group.matrixAutoUpdate = false;
    t.group.updateMatrix();
    t.grow = 0;
    t.yaw = Math.atan2(-pad.x, -pad.z);
    t.group.traverse((o) => {
      if (o.isMesh) o.userData.pick = { pad };
    });
    world.add(t.group);
    towers.push(t);
    pad.tower = t;
    pad.pop = 1;
    game.selPad = null;
    game.focus = t;
    const p = padTop(pad);

    shock(pad.x, TOP + 0.024, pad.z, def.color, 0.16, 0.55, 0.7);
    shock(pad.x, TOP + 0.024, pad.z, 0xfff0d8, 0.11, 0.4, 0.86);
    puff(pad.x, TOP + 0.03, pad.z, 0xcbb69a, 14, 0.05, 0.9, 0.06, 0.05, 0.55);
    burst(pad.x, TOP + 0.06, pad.z, def.color, 22, 0.35, 0.018, 0.8, 0.6);
    label(`−${def.cost}`, pad.x, TOP + 0.2, pad.z, C.amber, 0.9);
    return true;
  }
  function upgrade(t) {
    if (!t) return;
    const def = TOWERS[t.type];
    if (t.level >= 3) {
      toast("已达最高等级");
      return;
    }
    const cost = def.up[t.level - 1];
    if (game.gold < cost) {
      toast("金币不足");
      return;
    }
    game.gold -= cost;

    t.level += 1;
    applyLevel(t);
    t.pop = 1;

    pillar(t.x, TOP + 0.02, t.z, def.color);
    shock(t.x, TOP + 0.024, t.z, def.color, 0.14, 0.5, 0.75);
    burst(t.x, TOP + 0.12, t.z, def.color, 26, 0.3, 0.016, 1, -0.05, 0.6);
    label(`Lv ${t.level}`, t.x, TOP + 0.26, t.z, def.color, 1);
  }
  function sell(t) {
    if (!t) return;
    const refund = Math.round(investOf(t) * 0.65);
    game.gold += refund;

    const i = towers.indexOf(t);
    if (i >= 0) towers.splice(i, 1);
    world.remove(t.group);
    t.pad.tower = null;
    t.pad.pop = 1;
    game.focus = null;

    puff(t.x, TOP + 0.04, t.z, 0xbfae96, 18, 0.06, 1, 0.06, 0.06, 0.6);
    burst(t.x, TOP + 0.08, t.z, C.gold, 14, 0.3, 0.014, 0.7);
    label(`+${refund}`, t.x, TOP + 0.18, t.z, C.gold, 1);
  }

  function resetBoard() {
    enemies.forEach((e) => releaseEnemy(e));
    enemies.length = 0;
    dying.forEach((e) => releaseEnemy(e));
    dying.length = 0;
    towers.forEach((t) => {
      world.remove(t.group);
      t.pad.tower = null;
    });
    towers.length = 0;
    projectiles.forEach((p) => {
      fxRoot.remove(p.mesh);
      if (p.type === "bolt") boltPool.push(p.mesh);
      else firePool.push(p.mesh);
    });
    projectiles.length = 0;
    meteors.forEach((m) => {
      fxRoot.remove(m.rock);
      fxRoot.remove(m.warn);
      m.warn.material.dispose();
    });
    meteors.length = 0;
    debrisPool.forEach((d) => {
      d.live = false;
      d.m.visible = false;
    });
    frostSpikes.forEach((f) => {
      f.live = false;
      f.m.visible = false;
    });
    hpBgInst.count = hpTrailInst.count = hpFillInst.count = 0;
    shake.mag = 0;
    Object.assign(game, {
      gold: 260,
      lives: 20,
      wave: 0,
      kills: 0,
      score: 0,
      queue: [],
      clock: 0,
      waveTotal: 0,
      waveDone: 0,
      combo: 0,
      comboT: 0,
      lastTier: 0,
      lastBannerAt: -10,
      slowMo: 0,
      skills: { meteor: 0, frost: 0 },
      armedSkill: null,
      boss: null,
      selPad: null,
      focus: null,
      paused: false,
      matchT: 0,
      firstBlood: false,
      warned: false,
    });
    coreGem.visible = true;
    coreShards.forEach((s) => {
      s.visible = true;
    });
  }
  function startGame() {
    _worldSettled = false;
    resetBoard();
    game.state = "build";
    game.countdown = game.countdownMax = 30;

    banner("CANYON GUARD", "欢迎来到峡谷", "点亮符文地块，在敌军到达前布防");
  }
  function startWave() {
    if (game.state !== "build") return;
    game.wave += 1;
    const w = WAVES[game.wave - 1];
    game.queue = [];
    w.g.forEach((grp) => {
      for (let i = 0; i < grp.n; i += 1) game.queue.push({ k: grp.k, t: grp.at + i * grp.gap });
    });
    game.queue.sort((a, b) => a.t - b.t);
    game.waveTotal = game.queue.length;
    game.waveDone = 0;
    game.clock = 0;
    game.state = "wave";

    banner(`WAVE ${String(game.wave).padStart(2, "0")} / ${WAVES.length}`, w.name, w.sub);

    shock(PORTAL.x, TOP + 0.01, PORTAL.z, C.rose, 0.3, 0.9, 0.8);
    burst(PORTAL.x, TOP + 0.1, PORTAL.z, C.rose, 40, 0.35, 0.02, 1.1, 0.1, 0.2);
  }
  function callWave() {
    if (game.state !== "build") return;
    const bonus = Math.ceil(game.countdown) * (game.wave > 0 ? 2 : 1);
    if (bonus > 0) {
      game.gold += bonus;

      label(`+${bonus}`, BASTION.x, TOP + 0.62, BASTION.z, C.gold, 1.1);

      toast(`提前召唤 · +${bonus} 金币`);
    }
    startWave();
  }
  function waveCleared() {
    const bonus = 25 + game.wave * 6;
    game.gold += bonus;

    if (game.wave >= WAVES.length) {
      victory();
      return;
    }
    game.state = "build";
    game.countdown = game.countdownMax = 18;
    game.warned = false;

    banner(
      `WAVE ${String(game.wave).padStart(2, "0")} CLEARED`,
      "兵线清除",
      `奖励 +${bonus} 金币 · 下一波：${WAVES[game.wave].name}`,
    );
    label(`+${bonus}`, BASTION.x, TOP + 0.62, BASTION.z, C.gold, 1.2);
  }
  function stars() {
    return game.lives >= 18 ? 3 : game.lives >= 10 ? 2 : 1;
  }
  function finish(won) {
    game.state = won ? "won" : "lost";
    game.selPad = null;
    game.focus = null;
    if (won) game.score += game.lives * 150;
  }
  function victory() {
    finish(true);

    banner("VICTORY", "胜利", "水晶安然无恙");

    game.fireworks = 4.5;
  }
  function defeat() {
    finish(false);

    banner("DEFEAT", "失败", "我方水晶已被摧毁");

    const c = _v1.set(0, 0, 0);
    core.getWorldPosition(c);
    world.worldToLocal(c);
    burst(c.x, c.y, c.z, C.teal, 80, 0.6, 0.024, 1.6, 0.6, 0.3);
    shock(BASTION.x, TOP + 0.02, BASTION.z, C.teal, 0.5, 1.2, 0.85);
    coreGem.visible = false;
    coreShards.forEach((s) => {
      s.visible = false;
    });
  }

  function spawnEnemy(kind) {
    const e = makeEnemy(kind, game.wave);
    samplePath(0, _sp);
    e.root.position.set(_sp.x, TOP, _sp.z);
    e.yaw = Math.atan2(_sp.tx, _sp.tz);
    e.root.scale.setScalar(0.01);
    world.add(e.root);
    enemies.push(e);
    const p = _v2.set(PORTAL.x, TOP + 0.1, PORTAL.z);
    flash(p.x, p.y, p.z, C.rose, 0.18, 0.25);
    burst(p.x, p.y, p.z, C.rose, 10, 0.25, 0.014, 0.6, 0.2);
    if (e.def.boss) {
      game.boss = e;

      shock(PORTAL.x, TOP + 0.01, PORTAL.z, C.rose, 0.45, 1.2, 0.86);
      announce("暴君降临");
    }
  }
  const _sp = { x: 0, z: 0, tx: 0, tz: 1 };

  function damage(e, amount, kind) {
    if (e.dead) return;
    const armor = kind === "burn" || kind === "meteor" || kind === "frost" ? 0 : e.def.armor || 0;
    const dmg = Math.max(amount * 0.3, amount - armor);
    e.hp -= dmg;
    if (kind !== "burn") {
      e.flash = 1;
      e.hpTrailHold = 0.16;
      const squashAmt = e.def.boss
        ? 0.35
        : kind === "splash" || kind === "meteor"
          ? 0.95
          : kind === "beam"
            ? 0.6
            : 0.45;
      e.hitSquash = Math.max(e.hitSquash, squashAmt);
    }
    if (armor > 0 && kind === "bolt") {
      const p = e.root.position;
      burst(p.x, p.y + e.def.c, p.z, 0xfff2c2, 5, 0.38, 0.01, 0.24, 0.8, 0.35);
      flash(p.x, p.y + e.def.c, p.z, 0xfff6d0, 0.06, 0.09);
    } else if (kind !== "burn") {
    }
    if (e.hp <= 0) kill(e);
  }
  function kill(e) {
    e.dead = true;
    e.deathT = 0;
    e.deathStage = 0;
    e.deathDur = e.def.boss ? 1.75 : e.kind === "bulwark" ? 0.52 : e.kind === "wisp" ? 0.44 : 0.4;
    samplePath(e.dist, _sp);
    e.deathVx = -_sp.tx * (e.kind === "runner" ? 0.28 : 0.18) + rand(-0.06, 0.06);
    e.deathVz = -_sp.tz * (e.kind === "runner" ? 0.28 : 0.18) + rand(-0.06, 0.06);
    e.deathVy = e.kind === "wisp" ? -0.18 : 0.22;
    e.deathY = e.root.position.y;
    const i = enemies.indexOf(e);
    if (i >= 0) enemies.splice(i, 1);
    dying.push(e);
    game.waveDone += 1;
    game.kills += 1;
    game.combo = game.comboT > 0 ? game.combo + 1 : 1;
    if (game.combo === 1) game.lastTier = 0;
    game.comboT = game.comboMaxT;
    if (!game.firstBlood) {
      game.firstBlood = true;
      game.lastBannerAt = game.time;
      announce("旗开得胜");
    } else {
      const tiers = [
        [30, "天下无双"],
        [20, "二十连霸"],
        [10, "十连超神"],
        [5, "五连绝世"],
      ];
      for (const [need, bannerTxt] of tiers) {
        if (game.combo >= need && game.lastTier < need) {
          game.lastTier = need;
          if (game.time - game.lastBannerAt >= 3.2) {
            game.lastBannerAt = game.time;
            announce(bannerTxt);
          }
          break;
        }
      }
    }
    const gold = e.def.gold;
    game.gold += gold;
    game.score += gold * 10 + 20 + Math.min(game.combo, 30) * 5;

    const p = e.root.position;
    const y = p.y + e.def.c;
    const color = { grub: 0xff5a5a, runner: 0xd070ff, bulwark: 0xffa060, wisp: 0xff5a8a, colossus: C.violet }[
      e.kind
    ];
    if (e.def.boss) {
      game.slowMo = 0.85;
      game.boss = null;
      addShake(0.0042);

      flash(p.x, y, p.z, 0xffffff, 0.45, 0.24);
      burst(p.x, y, p.z, C.rose, 42, 0.45, 0.024, 0.9, 0.5);
    } else if (e.kind === "bulwark") {
      spawnDebris(p.x, y, p.z, [C.wood, C.red, C.iron, C.gold], 6, 0.42, 1.05);
      burst(p.x, y, p.z, 0xffa060, 26, 0.4, 0.018, 0.85, 0.8);
      flash(p.x, y, p.z, 0xffb870, 0.22, 0.2);
      puff(p.x, p.y + 0.02, p.z, 0x5c4c54, 10, 0.06, 0.95, 0.05, 0.06, 0.55);
      addShake(0.0014);
    } else {
      burst(p.x, y, p.z, color, 16, 0.32, 0.015, 0.75, 0.7);
      burst(p.x, y, p.z, 0xffffff, 5, 0.2, 0.011, 0.28, 0);
      flash(p.x, y, p.z, color, 0.14, 0.16);
      puff(p.x, p.y + 0.02, p.z, 0x9a8aa8, 5, 0.045, 0.7, 0.035, 0.045, 0.38);
    }
    coin(p.x, y, p.z);
    label(`+${gold}`, p.x, y + 0.05, p.z, C.gold, e.def.boss ? 1.4 : 0.8);
    const lp = _v2.set(p.x, y, p.z).clone();
  }
  function hitCore(loss) {
    if (game.state === "lost" || game.state === "won") return;
    game.lives = Math.max(0, game.lives - loss);

    game.coreHit = 1;
    addShake(loss >= 3 ? 0.0038 : 0.0022);

    shock(BASTION.x, TOP + 0.02, BASTION.z, 0xff5070, 0.32, 0.7, 0.82);
    burst(BASTION.x, TOP + 0.3, BASTION.z, 0xff6f91, 20, 0.3, 0.016, 0.8);
    label(`−${loss}`, BASTION.x, TOP + 0.56, BASTION.z, 0xff6f91, 1.1);
    if (game.lives <= 0) defeat();
  }
  function leak(e) {
    e.dead = true;
    const i = enemies.indexOf(e);
    if (i >= 0) enemies.splice(i, 1);
    releaseEnemy(e);
    game.waveDone += 1;
    const loss = e.kind === "bulwark" ? 2 : 1;
    hitCore(loss);
  }

  const boltPool = [];
  function getBolt() {
    let m = boltPool.pop();
    if (!m) {
      m = new THREE.Mesh(boltGeo, M.vc);
      m.raycast = noRaycast;
    }
    m.visible = true;
    fxRoot.add(m);
    return m;
  }
  const fireGeo = geo("fireball", () => new THREE.IcosahedronGeometry(0.013, 1));
  const firePool = [];
  function getFire() {
    let m = firePool.pop();
    if (!m) {
      m = new THREE.Mesh(fireGeo, M.molten);
      m.raycast = noRaycast;
      m.add(glowSprite(C.coral, 0.1, 0.9));
    }
    fxRoot.add(m);
    return m;
  }
  function muzzleOf(t, out) {
    t.muzzle.getWorldPosition(out);
    world.worldToLocal(out);
    return out;
  }
  function enemyCenter(e, out) {
    out.copy(e.root.position);
    out.y += e.def.c;
    return out;
  }
  function fire(t, target) {
    const def = TOWERS[t.type];
    const from = muzzleOf(t, new THREE.Vector3());
    if (t.type === "ballista") {
      const m = getBolt();
      m.position.copy(from);
      projectiles.push({
        type: "bolt",
        mesh: m,
        pos: m.position,
        target,
        last: enemyCenter(target, new THREE.Vector3()),
        dmg: towerStat(t, "dmg"),
        speed: 2.4,
      });
      t.recoil = 1;
      t.parts.bolt.visible = false;
      flash(from.x, from.y, from.z, C.amber, 0.06, 0.1);
    } else if (t.type === "prism") {
      const to = enemyCenter(target, new THREE.Vector3());
      const dir = to.clone().sub(from).normalize();
      const reach = towerStat(t, "range") * 1.2;
      const hits = enemies
        .filter((e) => {
          const c = enemyCenter(e, _v1);
          const rel = c.sub(from);
          const along = rel.dot(dir);
          if (along < 0 || along > reach) return false;
          return rel.addScaledVector(dir, -along).length() < 0.045 + (e.def.boss ? 0.05 : 0);
        })
        .sort((a, b) => b.dist - a.dist)
        .slice(0, towerStat(t, "pierce"));
      if (!hits.includes(target)) hits.unshift(target);
      let far = 0;
      hits.forEach((e) => {
        far = Math.max(far, enemyCenter(e, _v1).sub(from).dot(dir));
      });
      const end = from.clone().addScaledVector(dir, Math.max(far + 0.04, 0.1));
      beam(from, end, C.teal, 0.006 + t.level * 0.0015, 0.22);
      beam(from, end, 0xffffff, 0.0025, 0.12);
      flash(from.x, from.y, from.z, C.teal, 0.12, 0.16);
      const dmg = towerStat(t, "dmg");
      hits.forEach((e) => {
        const c = enemyCenter(e, new THREE.Vector3());
        burst(c.x, c.y, c.z, C.teal, 8, 0.25, 0.012, 0.4, 0.3);
        damage(e, dmg, "beam");
      });
      t.charge = 0;
    } else {
      const T = clamp(from.distanceTo(target.root.position) / 0.7, 0.55, 0.95);
      samplePath(target.dist + target.speed * T, _sp);
      const end = new THREE.Vector3(_sp.x - _sp.tz * target.lane, TOP + 0.005, _sp.z + _sp.tx * target.lane);
      const m = getFire();
      m.position.copy(from);
      projectiles.push({
        type: "fire",
        mesh: m,
        start: from.clone(),
        end,
        t: 0,
        T,
        h: 0.1 + from.distanceTo(end) * 0.35,
        dmg: towerStat(t, "dmg"),
        splash: towerStat(t, "splash"),
        burn: towerStat(t, "burn"),
      });
      t.recoil = 1;
      flash(from.x, from.y, from.z, C.coral, 0.1, 0.14);
      puff(from.x, from.y, from.z, 0x6a5a5a, 4, 0.03, 0.6, 0.02, 0.06, 0.45);
    }
  }
  function explode(p) {
    const r = p.splash;
    flash(p.end.x, p.end.y + 0.02, p.end.z, 0xffa860, r * 2.4, 0.22);
    shock(p.end.x, TOP + 0.006, p.end.z, C.coral, r * 1.15, 0.45, 0.72);
    shock(p.end.x, TOP + 0.007, p.end.z, 0xffe0b0, r * 0.7, 0.3, 0.6);
    burst(p.end.x, p.end.y + 0.02, p.end.z, 0xffa040, 26, 0.45, 0.018, 0.6, 1.1, 0.6);
    burst(p.end.x, p.end.y + 0.02, p.end.z, 0xffe6a0, 10, 0.25, 0.01, 0.35, 0.5, 0.8);
    puff(p.end.x, p.end.y + 0.01, p.end.z, 0x4a3a40, 10, 0.06, 1.2, 0.05, 0.07, 0.55);
    addShake(0.0016);
    enemies.slice().forEach((e) => {
      if (e.fly) return;
      const d = Math.hypot(e.root.position.x - p.end.x, e.root.position.z - p.end.z);
      if (d <= r) {
        const falloff = 1 - (d / r) * 0.45;
        damage(e, p.dmg * falloff, "splash");
        if (!e.dead) {
          e.burn = Math.max(e.burn, 2.2);
          e.burnDps = Math.max(e.burnDps, p.burn);
          if (!e.def.boss) {
            e.dist = Math.max(0, e.dist - 0.032 * falloff);
            e.stagger = Math.max(e.stagger, 0.14);
            e.hop = Math.max(e.hop, 0.65 * falloff);
          }
        }
      }
    });
  }

  function stepGame(dt) {
    if (game.state === "build" || game.state === "wave") {
      if (game.skills.meteor > 0) game.skills.meteor = Math.max(0, game.skills.meteor - dt);
      if (game.skills.frost > 0) game.skills.frost = Math.max(0, game.skills.frost - dt);
    }
    for (let i = meteors.length - 1; i >= 0; i -= 1) {
      const m = meteors[i];
      m.t += dt;
      const k = clamp(m.t / m.dur, 0, 1);
      const ease = k * k;
      m.rock.position.lerpVectors(m.start, m.end, ease);
      m.rock.rotation.x += dt * 10;
      m.rock.rotation.y += dt * 8;
      const mp = m.rock.position;
      glow.spawn(
        mp.x + rand(-0.02, 0.02),
        mp.y,
        mp.z + rand(-0.02, 0.02),
        rand(-0.04, 0.04),
        rand(0.04, 0.12),
        rand(-0.04, 0.04),
        0.35,
        0.032,
        0.006,
        0xff7a28,
        1,
        -0.05,
        0.5,
      );
      haze.spawn(mp.x, mp.y + 0.01, mp.z, 0, 0.04, 0, 0.65, 0.024, 0.055, 0x3b2c32, 0.45, -0.01, 0.5, 1);
      m.warn.scale.setScalar(m.r * (0.72 + 0.28 * k));
      m.warn.material.uniforms.uGlow.value = 0.8 + k * 1.4;
      if (k >= 1) {
        impactMeteor(m);
        fxRoot.remove(m.rock);
        fxRoot.remove(m.warn);
        m.warn.material.dispose();

        meteors.splice(i, 1);
      }
    }
    if (game.state === "build") {
      if (game.autoWave) game.countdown -= dt;
      if (!game.warned && game.countdown <= 5) {
        game.warned = true;
        const n = game.wave + 1;
        announce(n >= WAVES.length ? "最终波 · 5 秒后抵达" : `第 ${n} 波敌军 · 5 秒后抵达`, true, true);
      }
      if (game.countdown <= 0) startWave();
    }
    if (game.state === "wave") {
      game.clock += dt;
      while (game.queue.length && game.queue[0].t <= game.clock) spawnEnemy(game.queue.shift().k);
      if (!game.queue.length && !enemies.length && !dying.some((d) => d.def.boss)) waveCleared();
    }
    if (game.comboT > 0) {
      game.comboT = Math.max(0, game.comboT - dt);
      if (game.comboT <= 0) {
        game.combo = 0;
        game.lastTier = 0;
      }
    }

    for (let i = enemies.length - 1; i >= 0; i -= 1) {
      const e = enemies[i];
      e.spawnT += dt;
      if (e.slowT > 0) {
        e.slowT -= dt;
        if (e.slowT <= 0) {
          e.slowT = 0;
          e.slow = 1;
        } else if (Math.random() < dt * 8 * FX.k) {
          const p = e.root.position;
          glow.spawn(
            p.x + rand(-0.02, 0.02),
            p.y + e.def.c * rand(0.4, 1.4),
            p.z + rand(-0.02, 0.02),
            rand(-0.01, 0.01),
            rand(-0.02, 0.02),
            rand(-0.01, 0.01),
            0.4,
            0.011,
            0.003,
            0x8ceeff,
            0.85,
            0.04,
            1,
          );
        }
      }
      if (e.burn > 0) {
        e.burn -= dt;
        damage(e, e.burnDps * dt, "burn");
        if (e.dead) continue;
        e.trailT -= dt;
        if (e.trailT <= 0) {
          e.trailT = 0.06;
          const p = e.root.position;
          glow.spawn(
            p.x + rand(-0.01, 0.01),
            p.y + e.def.c * 1.4,
            p.z + rand(-0.01, 0.01),
            rand(-0.01, 0.01),
            rand(0.05, 0.1),
            rand(-0.01, 0.01),
            rand(0.3, 0.6),
            0.012,
            0.004,
            0xff8a3a,
            1,
            -0.05,
            1,
          );
        }
      }
      if (e.stagger > 0) e.stagger = Math.max(0, e.stagger - dt);
      if (e.hop > 0) e.hop = Math.max(0, e.hop - dt * 4.5);

      const moveMul = (e.slowT > 0 ? e.slow : 1) * (e.stagger > 0 ? 0.15 : 1);
      if (e.def.boss && e.siege) {
        samplePath(pathLen - 0.08, _sp);
        e.root.position.set(_sp.x, TOP - 0.006, _sp.z);
        const targetYaw = Math.atan2(BASTION.x - _sp.x, BASTION.z - _sp.z);
        e.yaw += angleTo(e.yaw, targetYaw) * Math.min(1, dt * 8);
        e.body.rotation.y = e.yaw;
        e.siegeCd -= dt * moveMul;
        if (e.siegeSwing > 0) e.siegeSwing = Math.max(0, e.siegeSwing - dt * 3.2);
        if (e.siegeCd <= 0) {
          e.siegeCd = 2.2;
          e.siegeSwing = 1;

          hitCore(3);
        }
        animateEnemy(e, dt * moveMul);
        continue;
      }

      e.dist += e.speed * moveMul * dt;
      if (e.def.boss && e.dist >= pathLen - 0.08) {
        e.dist = pathLen - 0.08;
        e.siege = true;
        e.siegeCd = 0.55;
        announce("暴君正在摧毁水晶", false, true);
      } else if (e.dist >= pathLen) {
        leak(e);
        continue;
      }
      samplePath(e.dist, _sp);
      const lane = e.lane * smooth(0, 0.3, e.dist) * (1 - smooth(pathLen - 0.3, pathLen, e.dist));
      const x = _sp.x - _sp.tz * lane;
      const z = _sp.z + _sp.tx * lane;
      e.phase += dt * e.speed * moveMul * 55;
      let y = TOP - 0.006;
      if (e.fly) y = TOP + 0.12 + Math.sin(game.time * 2.4 + e.lane * 80) * 0.012;
      else if (e.kind === "runner") y += Math.abs(Math.sin(e.phase)) * 0.008;
      if (e.hop > 0 && !e.fly) y += Math.sin(e.hop * Math.PI) * 0.022;
      e.root.position.set(x, y, z);
      const targetYaw = Math.atan2(_sp.tx, _sp.tz);
      e.yaw += angleTo(e.yaw, targetYaw) * Math.min(1, dt * 8);
      e.body.rotation.y = e.yaw;
      animateEnemy(e, dt * moveMul);
    }

    for (const t of towers) {
      t.cd -= dt;
      const rate = towerStat(t, "rate");
      const range = towerStat(t, "range");
      let best = null;
      for (const e of enemies) {
        if (e.fly && !TOWERS[t.type].air) continue;
        if (e.spawnT < 0.3) continue;
        const d = Math.hypot(e.root.position.x - t.x, e.root.position.z - t.z);
        if (d <= range && (!best || e.dist > best.dist)) best = e;
      }
      if (best) {
        const want = Math.atan2(best.root.position.x - t.x, best.root.position.z - t.z);
        const diff = angleTo(t.yaw, want);
        t.yaw += diff * Math.min(1, dt * 10);
        if (t.type === "prism") t.charge = Math.min(1, t.charge + dt * (1.25 / rate));
        if (t.type === "ballista") t.draw = clamp(1 - t.cd / (rate * 0.55), 0, 1);
        if (t.type === "ember") t.windup = clamp(1 - t.cd / 0.35, 0, 1);
        if (t.cd <= 0 && (t.type === "prism" || Math.abs(diff) < 0.3)) {
          fire(t, best);
          t.cd = rate;
          t.draw = 0;
          t.windup = 0;
        }
      } else {
        t.yaw += dt * 0.25;
        if (t.type === "prism") t.charge = Math.max(0, t.charge - dt);
        if (t.type === "ballista") t.draw = Math.max(0, t.draw - dt * 3);
        if (t.type === "ember") t.windup = Math.max(0, t.windup - dt * 4);
      }
      if (t.type === "ballista" && !t.parts.bolt.visible && t.cd < rate * 0.55) t.parts.bolt.visible = true;
    }

    for (let i = projectiles.length - 1; i >= 0; i -= 1) {
      const p = projectiles[i];
      if (p.type === "bolt") {
        if (p.target && !p.target.dead) enemyCenter(p.target, p.last);
        const delta = _v1.copy(p.last).sub(p.pos);
        const dist = delta.length();
        const step = p.speed * dt;
        if (dist <= step + 0.006) {
          if (p.target && !p.target.dead) {
            damage(p.target, p.dmg, "bolt");
            burst(p.last.x, p.last.y, p.last.z, C.amber, 8, 0.28, 0.012, 0.35, 0.6);
          } else puff(p.last.x, p.last.y, p.last.z, 0xcbb69a, 3, 0.03, 0.4, 0.02, 0.03, 0.4);
          fxRoot.remove(p.mesh);
          boltPool.push(p.mesh);
          projectiles.splice(i, 1);
          continue;
        }
        delta.multiplyScalar(1 / dist);
        p.pos.addScaledVector(delta, step);
        p.mesh.quaternion.setFromUnitVectors(Z_AXIS, delta);
        glow.spawn(p.pos.x, p.pos.y, p.pos.z, 0, 0, 0, 0.18, 0.009, 0.002, 0xffc070, 0.7, 0, 0);
      } else if (p.type === "fire") {
        p.t += dt / p.T;
        const k = Math.min(1, p.t);
        p.mesh.position.lerpVectors(p.start, p.end, k);
        p.mesh.position.y += Math.sin(k * Math.PI) * p.h;
        p.mesh.rotation.x += dt * 9;
        p.mesh.rotation.y += dt * 7;
        const mp = p.mesh.position;
        glow.spawn(
          mp.x,
          mp.y,
          mp.z,
          rand(-0.02, 0.02),
          rand(0.0, 0.04),
          rand(-0.02, 0.02),
          rand(0.25, 0.45),
          0.02,
          0.004,
          0xff7a30,
          0.9,
          -0.05,
          0.5,
        );
        if (Math.random() < 0.5)
          haze.spawn(mp.x, mp.y, mp.z, 0, 0.02, 0, 0.7, 0.012, 0.03, 0x4a4048, 0.35, -0.01, 0.5, 1);
        if (k >= 1) {
          explode(p);
          fxRoot.remove(p.mesh);
          firePool.push(p.mesh);
          projectiles.splice(i, 1);
        }
      }
    }
  }

  function animateEnemy(e, dt) {
    const ph = e.phase;
    if (e.flash > 0) e.flash = Math.max(0, e.flash - dt * 7);
    if (e.hitSquash > 0) e.hitSquash = Math.max(0, e.hitSquash - dt * 8.5);
    if (e.hpTrailHold > 0) e.hpTrailHold = Math.max(0, e.hpTrailHold - dt);
    else if (e.hpTrail > e.hp) e.hpTrail = Math.max(e.hp, e.hpTrail - e.maxHp * 0.9 * dt);
    if (e.flash > 0.01) {
      e.mat.emissive.copy(hexColor(0xffffff));
      e.mat.emissiveIntensity = e.kind === "wisp" ? 0.35 + e.flash * 1.1 : e.flash * 0.72;
    } else if (e.slowT > 0) {
      e.mat.emissive.copy(hexColor(0x4fc3ff));
      e.mat.emissiveIntensity = 0.34 + 0.1 * Math.sin(game.time * 7 + e.phase);
    } else if (e.burn > 0) {
      e.mat.emissive.copy(hexColor(0xff5a18));
      e.mat.emissiveIntensity = 0.28 + 0.12 * Math.sin(game.time * 14 + e.phase);
    } else if (e.kind === "wisp") {
      e.mat.emissive.copy(hexColor(0xff4060));
      e.mat.emissiveIntensity = 0.3;
    } else {
      e.mat.emissiveIntensity = 0;
    }
    const grow = easeOutBack(clamp(e.spawnT / 0.35, 0, 1));
    e.root.scale.setScalar(Math.max(0.01, grow));
    const sq = e.hitSquash;
    const baseS = e.def.scale;
    e.body.scale.set(baseS * (1 + sq * 0.2), baseS * (1 - sq * 0.24), baseS * (1 + sq * 0.2));
    if (e.kind === "grub") {
      for (let i = 0; i < e.limbs.length; i += 1) {
        const l = e.limbs[i];
        const tri = (l.userData.i + (l.userData.side > 0 ? 0 : 1)) % 2;
        l.rotation.x = Math.sin(ph + tri * Math.PI) * 0.7;
      }
      e.body.rotation.z = Math.sin(ph) * 0.05;
    } else if (e.kind === "runner") {
      for (let i = 0; i < e.limbs.length; i += 1) {
        e.limbs[i].rotation.x = Math.sin(ph + (i % 2 ? Math.PI : 0)) * 0.9;
      }
      e.tail.rotation.y = Math.sin(ph * 0.7) * 0.5;
      e.body.rotation.x = Math.sin(ph) * 0.08;
    } else if (e.kind === "bulwark") {
      const rotDelta = (dt * e.speed) / 0.021;
      for (let i = 0; i < e.limbs.length; i += 1) {
        e.limbs[i].rotation.x += rotDelta;
      }
      e.body.position.y = Math.abs(Math.sin(ph * 0.8)) * 0.0015;
      e.body.rotation.x = Math.sin(ph * 0.8) * 0.02;
    } else if (e.kind === "colossus") {
      if (e.siege) {
        const wind = e.siegeCd < 0.55 ? clamp(1 - e.siegeCd / 0.55, 0, 1) : 0;
        const slam = e.siegeSwing;
        const armAng = slam > 0 ? 0.65 * slam : -2.1 * wind;
        for (let i = 0; i < e.limbs.length; i += 1) {
          const l = e.limbs[i];
          if (l.userData.arm) l.rotation.x = armAng;
          else l.rotation.x = 0;
        }
        e.body.rotation.x = slam > 0 ? 0.24 * slam : -0.18 * wind;
        e.body.rotation.z = 0;
        e.body.position.y = wind * 0.008;
      } else {
        for (let i = 0; i < e.limbs.length; i += 1) {
          const l = e.limbs[i];
          if (l.userData.arm) l.rotation.x = Math.sin(ph * 0.5 + (l.userData.i ? Math.PI : 0)) * 0.55;
          else l.rotation.x = Math.sin(ph * 0.5 + (l.userData.i ? 0 : Math.PI)) * 0.45;
        }
        e.body.position.y = Math.abs(Math.cos(ph * 0.5)) * 0.004 * (e.def.boss ? 2 : 1);
        e.body.rotation.z = Math.sin(ph * 0.5) * 0.06;
        e.body.rotation.x = 0;
        const step = Math.floor((ph * 0.5) / Math.PI);
        if (step !== e.lastStep) {
          e.lastStep = step;
          const p = e.root.position;
          puff(p.x, TOP, p.z, 0xa8977f, e.def.boss ? 6 : 2, e.def.boss ? 0.05 : 0.03, 0.7, 0.03, 0.02, 0.45);
          if (e.def.boss) {
            addShake(0.0013);
            shock(p.x, TOP + 0.004, p.z, 0xd8c3a0, 0.12, 0.5, 0.85);
          }
        }
      }
    } else if (e.kind === "wisp") {
      const flapRate = e.slowT > 0 ? 8 : 16;
      const f = Math.sin(game.time * flapRate + e.lane * 50);
      e.wings[0].rotation.z = f * 0.7;
      e.wings[1].rotation.z = -f * 0.7;
      e.trailT -= dt;
      if (e.trailT <= 0) {
        e.trailT = 0.04;
        const p = e.root.position;
        glow.spawn(
          p.x,
          p.y,
          p.z,
          rand(-0.01, 0.01),
          rand(0.01, 0.03),
          rand(-0.01, 0.01),
          0.5,
          0.016,
          0.003,
          e.slowT > 0 ? 0x7ce6ff : C.rose,
          0.8,
          -0.02,
          1,
        );
      }
    }
  }

  // ───────────────────────────── ambient motion ─────────────────────────────
  const amb = { fire: 0, cloud: 0, mist: 0, portal: 0, core: 0, ember: 0 };
  let _worldSettled = false;
  function ambient(dt, t) {
    const intro = game.intro;
    const introActive = intro < 1.85;
    let worldMoved = introActive;
    if (introActive) {
      const introK = easeOutBack(clamp(intro / 1.6, 0, 1));
      world.scale.setScalar(Math.max(0.001, introK));
      world.rotation.y = (1 - easeOutCubic(clamp(intro / 1.8, 0, 1))) * -0.6;
    } else if (!_worldSettled) {
      world.scale.setScalar(1);
      world.rotation.y = 0;
      worldMoved = true;
    }
    if (shake.mag > 0.00004) {
      shake.mag *= Math.exp(-14 * dt);
      shake.x = Math.sin(t * 73) * shake.mag;
      shake.y = Math.cos(t * 97) * shake.mag * 0.7;
      shake.z = Math.sin(t * 61 + 1.3) * shake.mag;
      world.position.set(shake.x, shake.y, shake.z);
      worldMoved = true;
      _worldSettled = false;
    } else if (!_worldSettled) {
      shake.mag = 0;
      world.position.set(0, 0, 0);
      worldMoved = true;
      if (!introActive) _worldSettled = true;
    }
    if (worldMoved) {
      world.updateMatrix();
      world.matrixWorldNeedsUpdate = true;
    }

    for (let i = 0; i < shards.length; i += 1) {
      const s = shards[i];
      const u = s.userData;
      u.a += u.sp * dt;
      s.position.set(Math.cos(u.a) * u.r, u.y + Math.sin(t * 0.8 + u.ph) * 0.02, Math.sin(u.a) * u.r);
      s.rotation.set(s.rotation.x + dt * 0.2, s.rotation.y + dt * 0.3, s.rotation.z);
    }
    for (let i = 0; i < lanternGlows.length; i += 1) {
      const g2 = lanternGlows[i];
      const ph = g2.userData.ph;
      g2.material.opacity = 0.75 + Math.sin(t * 9 + ph) * 0.08 + Math.sin(t * 23 + ph * 2) * 0.05;
    }

    const waveOn = game.state === "wave";
    const power = waveOn ? 1.15 : 0.7;
    vortexU.uPower.value += (power - vortexU.uPower.value) * Math.min(1, dt * 2);
    vortex.rotation.z -= dt * 0.6;
    portalRune.material.uniforms.uGlow.value = 0.5 + (waveOn ? 0.5 : 0) + Math.sin(t * 2) * 0.1;

    core.position.y = 0.3 + Math.sin(t * 1.4) * 0.01;
    coreGem.rotation.y += dt * 0.9;
    coreRings[0].rotation.z += dt * 0.7;
    coreRings[1].rotation.z -= dt * 0.5;
    const lifeK = game.lives / 20;
    if (game.coreHit > 0) game.coreHit = Math.max(0, game.coreHit - dt * 2);
    const coreHit = game.coreHit || 0;
    const cBlue = hexColor(0x2a7cff);
    if (coreHit > 0) {
      const cRed = hexColor(0xff3060);
      coreMat.emissive.r = cBlue.r + (cRed.r - cBlue.r) * coreHit;
      coreMat.emissive.g = cBlue.g + (cRed.g - cBlue.g) * coreHit;
      coreMat.emissive.b = cBlue.b + (cRed.b - cBlue.b) * coreHit;
    } else {
      coreMat.emissive.copy(cBlue);
    }
    coreMat.emissiveIntensity = 0.8 + lifeK * 1.2 + coreHit * 2;
    coreGlow.material.opacity = 0.35 + lifeK * 0.55;
    beaconU.uPower.value = 0.3 + lifeK * 0.7;
    const bx = coreHit * Math.sin(t * 70) * 0.004;
    if (bastionBody.position.x !== bx) {
      bastionBody.position.x = bx;
      bastionBody.updateMatrix();
      bastionBody.matrixWorldNeedsUpdate = true;
    }
    for (let i = 0; i < coreShards.length; i += 1) {
      const s = coreShards[i];
      s.visible = coreGem.visible && game.lives > i * 4;
      const a = s.userData.a + t * 0.8;
      s.position.set(Math.cos(a) * 0.05, Math.sin(t * 2 + i) * 0.012, Math.sin(a) * 0.05);
      s.rotation.y += dt * 2;
    }

    const playing = game.state === "build" || game.state === "wave";
    for (let i = 0; i < pads.length; i += 1) {
      const pad = pads[i];
      const appear = clamp((intro - 0.9 - i * 0.07) / 0.45, 0, 1);
      const prevPop = pad.pop;
      pad.pop = Math.max(0, pad.pop - dt * 3);
      const sel = game.selPad === pad;
      const foc = game.focus && game.focus.pad === pad;
      const targetLift = sel ? 0.012 : 0;
      const prevLift = pad.lift;
      pad.lift += (targetLift - pad.lift) * Math.min(1, dt * 12);
      if (Math.abs(pad.lift - targetLift) < 1e-5) pad.lift = targetLift;
      const padMoved = appear < 1 || prevPop > 0 || pad.pop > 0 || pad.lift !== prevLift || pad._s !== 1;
      if (padMoved) {
        pad.group.position.y = TOP + pad.lift;
        const sc = appear >= 1 && pad.pop === 0 ? 1 : Math.max(0.001, easeOutBack(appear) * (1 + pad.pop * 0.08));
        pad._s = sc;
        pad.group.scale.setScalar(sc);
        pad.group.updateMatrix();
        pad.group.matrixWorldNeedsUpdate = true;
      }
      const u = pad.rune.material.uniforms;
      const idle = pad.tower ? 0.18 : playing ? 0.45 + Math.sin(t * 2.2 + i * 0.7) * 0.15 : 0.3;
      u.uGlow.value = sel || foc ? 1.1 : idle;
      u.uColor.value.copy(hexColor(pad.tower ? TOWERS[pad.tower.type].color : sel ? 0xffe2a8 : C.teal));
      u.uSpin.value = sel ? 0.35 : 0.08;
    }

    for (let ti = 0; ti < towers.length; ti += 1) {
      const tw = towers[ti];
      const prevGrow = tw.grow ?? 1;
      const prevPop = tw.pop || 0;
      tw.grow = Math.min(1, prevGrow + dt * 2.2);
      tw.pop = Math.max(0, prevPop - dt * 2.5);
      const s =
        tw.grow >= 1 && tw.pop === 0
          ? tw.baseScale
          : Math.max(0.001, easeOutBack(tw.grow)) *
            tw.baseScale *
            (1 + Math.sin((1 - tw.pop) * Math.PI) * tw.pop * 0.12);
      if (s !== tw._s) {
        tw._s = s;
        tw.group.scale.setScalar(s);
        tw.group.updateMatrix();
        tw.group.matrixWorldNeedsUpdate = true;
      }
      tw.recoil = Math.max(0, tw.recoil - dt * 6);
      if (tw.type === "ballista") {
        tw.parts.head.rotation.y = tw.yaw;
        tw.parts.flag.rotation.y = 0.18 * Math.sin(t * 7 + tw.x * 9);
        const draw = tw.draw || 0;
        tw.parts.stock.position.z = -tw.recoil * 0.014;
        tw.parts.cradle.rotation.x = -0.08 + tw.recoil * 0.12 - draw * 0.03;
        tw.parts.bolt.position.z = 0.024 - draw * 0.026;
        tw.parts.bow.scale.set(1 - draw * 0.06, 1, 1 + draw * 0.14);
        if (tw.parts.bow2.visible)
          tw.parts.bow2.scale.set(0.92 * (1 - draw * 0.06), 0.92, 0.92 * (1 + draw * 0.14));
        if (tw.parts.halo3.visible) tw.parts.halo3.rotation.z += dt * 1.4;
      } else if (tw.type === "prism") {
        tw.parts.head.position.y = 0.24 + Math.sin(t * 2 + tw.x * 9) * 0.006 + tw.charge * 0.008;
        tw.parts.gem.rotation.y += dt * (1 + tw.charge * 7);
        const gs = 1 + tw.charge * 0.16;
        tw.parts.gem.scale.set(0.03 * gs, 0.05 * gs, 0.03 * gs);
        tw.parts.orbit.rotation.y -= dt * (1.2 + tw.charge * 5.5);
        const orbR = 0.05 - tw.charge * 0.012;
        const oKids = tw.parts.orbit.children;
        for (let oi = 0; oi < oKids.length; oi += 1) {
          const cs = oKids[oi];
          const a = cs.userData.a || 0;
          cs.position.set(
            Math.cos(a) * orbR,
            Math.sin(a * 2 + t * 3) * 0.006 + tw.charge * 0.006,
            Math.sin(a) * orbR,
          );
        }
        tw.parts.ringA.rotation.z += dt * (2 + tw.charge * 4);
        if (tw.parts.ringB.visible) {
          tw.parts.ringB.rotation.z -= dt * (1.8 + tw.charge * 3);
          tw.parts.ringB.rotation.y += dt * 1.1;
        }
        tw.parts.halo.material.opacity = 0.35 + tw.charge * 0.65;
        const hs = 0.12 + tw.charge * 0.1;
        tw.parts.halo.scale.set(hs, hs, 1);
      } else {
        const wu = tw.windup || 0;
        tw.parts.head.rotation.y = tw.yaw;
        tw.parts.barrel.rotation.x = 0.62 - tw.recoil * 0.24 + wu * 0.08;
        tw.parts.barrel.position.y = -wu * 0.008 - tw.recoil * 0.01;
        tw.parts.heat.material.opacity = 0.45 + wu * 0.4 + Math.sin(t * 13 + tw.x * 7) * 0.12;
        const hs = 0.16 + wu * 0.07;
        tw.parts.heat.scale.set(hs, hs, 1);
      }
    }
    M.molten.emissiveIntensity = 2.1 + Math.sin(t * 11) * 0.25 + Math.sin(t * 27) * 0.15;

    const sel = game.selPad;
    const foc = game.focus;
    let want = 0;
    if (sel) {
      const ghost = ghostFor(game.build);
      for (const k in ghosts) ghosts[k].group.visible = ghosts[k] === ghost;
      ghost.group.position.set(sel.x, TOP + 0.02 + sel.lift + Math.sin(t * 3) * 0.004, sel.z);
      ghost.group.rotation.y = t * 0.6;
      ghost.group.scale.setScalar(0.95 + Math.sin(t * 4) * 0.02);
      rangeState.x = sel.x;
      rangeState.z = sel.z;
      rangeState.r = TOWERS[game.build].range[0];
      rangeU.uColor.value.copy(hexColor(TOWERS[game.build].color));
      want = 1;
    } else {
      for (const k in ghosts) ghosts[k].group.visible = false;
    }
    if (foc && towers.includes(foc)) {
      rangeState.x = foc.x;
      rangeState.z = foc.z;
      rangeState.r = towerStat(foc, "range");
      rangeU.uColor.value.copy(hexColor(TOWERS[foc.type].color));
      want = 1;
    }
    rangeState.op += (want - rangeState.op) * Math.min(1, dt * 10);
    rangeState.cur = lerp(rangeState.cur ?? rangeState.r, rangeState.r, Math.min(1, dt * 12));
    rangeRing.visible = rangeState.op > 0.01;
    rangeRing.position.set(rangeState.x, TOP + 0.004, rangeState.z);
    rangeRing.scale.setScalar(rangeState.cur * (0.9 + 0.1 * easeOutCubic(rangeState.op)));
    rangeU.uOpacity.value = rangeState.op;

    // particle emitters
    amb.cloud -= dt;
    if (amb.cloud <= 0 && haze.count < 380) {
      amb.cloud = 0.7 / FX.k;
      const a = rand(0, TAU);
      const r = rand(0.35, 1.25);
      haze.spawn(
        Math.cos(a) * r,
        rand(0.08, TOP - 0.12),
        Math.sin(a) * r,
        rand(-0.01, 0.01),
        rand(-0.002, 0.004),
        rand(-0.01, 0.01),
        rand(6, 10),
        0.12,
        0.22,
        [0xffffff, 0xe6f2ff, 0xfff4e0][(Math.random() * 3) | 0],
        0.12,
        0,
        0,
        1,
      );
    }
    amb.mist -= dt;
    if (amb.mist <= 0) {
      amb.mist = 0.12 / FX.k;
      haze.spawn(
        FALL_BOTTOM.x + rand(-0.03, 0.03),
        FALL_BOTTOM.y + rand(0, 0.02),
        FALL_BOTTOM.z + rand(-0.03, 0.03),
        fallDir.x * rand(0.01, 0.04),
        rand(0.01, 0.04),
        fallDir.z * rand(0.01, 0.04),
        rand(1.2, 2),
        0.03,
        0.12,
        0xeaf8ff,
        0.42,
        -0.005,
        0.5,
        1,
      );
    }
    amb.fire -= dt;
    if (amb.fire <= 0 && glow.count < 1500) {
      amb.fire = 0.16 / FX.k;
      const a = rand(0, TAU);
      const r = rand(0.15, 1.02);
      const x = Math.cos(a) * r;
      const z = Math.sin(a) * r;
      glow.spawn(
        x,
        TOP + rand(0.03, 0.16),
        z,
        rand(-0.015, 0.015),
        rand(-0.005, 0.015),
        rand(-0.015, 0.015),
        rand(2.5, 5),
        0.012,
        0.012,
        Math.random() < 0.7 ? 0xffd27a : 0x9ff5e6,
        0.9,
        0,
        0.2,
        1,
      );
    }
    amb.portal -= dt;
    if (amb.portal <= 0) {
      amb.portal = waveOn ? 0.03 : 0.09;
      const a = rand(0, TAU);
      const pr = 0.16;
      const px = PORTAL.x + Math.cos(a) * pr;
      const pz = PORTAL.z + Math.sin(a) * pr;
      glow.spawn(
        px,
        TOP + rand(0.01, 0.2),
        pz,
        (PORTAL.x - px) * 0.9,
        rand(0.01, 0.05),
        (PORTAL.z - pz) * 0.9,
        0.9,
        0.012,
        0.002,
        Math.random() < 0.5 ? C.rose : C.violet,
        0.9,
        0,
        0.3,
      );
    }
    amb.core -= dt;
    if (amb.core <= 0 && coreGem.visible) {
      amb.core = 0.14;
      glow.spawn(
        BASTION.x + rand(-0.04, 0.04),
        TOP + 0.38,
        BASTION.z + rand(-0.04, 0.04),
        0,
        rand(0.04, 0.09),
        0,
        rand(1, 1.8),
        0.01,
        0.003,
        C.teal,
        0.9,
        -0.01,
        0.2,
      );
    }
    amb.ember -= dt;
    if (amb.ember <= 0) {
      amb.ember = 0.18;
      for (let ti = 0; ti < towers.length; ti += 1) {
        const tw = towers[ti];
        if (tw.type !== "ember" || Math.random() < 0.4) continue;
        glow.spawn(
          tw.x + rand(-0.03, 0.03),
          TOP + 0.13,
          tw.z + rand(-0.03, 0.03),
          rand(-0.01, 0.01),
          rand(0.05, 0.12),
          rand(-0.01, 0.01),
          rand(0.6, 1.1),
          0.012,
          0.003,
          0xff8a3a,
          1,
          -0.04,
          0.6,
        );
      }
    }
    if (game.fireworks > 0) {
      game.fireworks -= dt;
      if (Math.random() < dt * 3.2) {
        const x = rand(-0.6, 0.6);
        const z = rand(-0.6, 0.6);
        const y = TOP + rand(0.5, 0.85);
        const c = [C.amber, C.teal, C.rose, C.violet, 0xfff2d8][(Math.random() * 5) | 0];
        burst(x, y, z, c, 90, 0.55, 0.032, 1.6, 0.3, 0);
        burst(x, y, z, 0xffffff, 16, 0.25, 0.018, 0.5, 0.2, 0);
        flash(x, y, z, c, 0.5, 0.3);
      }
    }
  }

  function stepFx(dt) {
    glow.update(dt);
    haze.update(dt);
    for (let i = 0; i < shocks.length; i += 1) {
      const s = shocks[i];
      if (!s.live) continue;
      s.t += dt;
      const k = s.t / s.dur;
      if (k >= 1) {
        s.live = false;
        s.mesh.visible = false;
        continue;
      }
      s.mesh.scale.setScalar(Math.max(0.001, s.r * easeOutCubic(k)));
      s.mesh.material.uniforms.uOpacity.value = (1 - k) * (1 - k);
    }
    for (let i = 0; i < beams.length; i += 1) {
      const b = beams[i];
      if (!b.live) continue;
      b.t += dt;
      const k = b.t / b.dur;
      if (k >= 1) {
        b.live = false;
        b.mesh.visible = false;
        continue;
      }
      b.mesh.material.uniforms.uOpacity.value = 1 - k;
      b.mesh.scale.x = b.mesh.scale.z = b.w * (1 + k * 0.6);
    }
    for (let i = 0; i < pillars.length; i += 1) {
      const p = pillars[i];
      if (!p.live) continue;
      p.t += dt;
      const k = p.t / 0.9;
      if (k >= 1) {
        p.live = false;
        p.mesh.visible = false;
        continue;
      }
      p.mesh.scale.set(0.075 * (1 - k * 0.3), 0.45 * easeOutCubic(Math.min(1, k * 2.5)), 0.075 * (1 - k * 0.3));
      p.mesh.material.uniforms.uOpacity.value = Math.sin(Math.PI * Math.min(1, k * 1.2));
    }
    for (let i = 0; i < flashes.length; i += 1) {
      const f = flashes[i];
      if (!f.live) continue;
      f.t += dt;
      const k = f.t / f.dur;
      if (k >= 1) {
        f.live = false;
        f.s.visible = false;
        continue;
      }
      const s = f.size * (0.6 + k * 0.6);
      f.s.scale.set(s, s, 1);
      f.s.material.opacity = 1 - k;
    }
    for (let i = 0; i < coins.length; i += 1) {
      const c = coins[i];
      if (!c.live) continue;
      c.t += dt;
      const k = c.t / 0.9;
      if (k >= 1) {
        c.live = false;
        c.m.visible = false;
        continue;
      }
      c.m.position.set(c.x, c.y + easeOutCubic(k) * 0.12, c.z);
      c.m.rotation.y += dt * 14;
      c.m.material.opacity = 1 - smooth(0.6, 1, k);
      c.m.scale.setScalar(1 + Math.sin(k * Math.PI) * 0.3);
    }
    for (let i = 0; i < debrisPool.length; i += 1) {
      const d = debrisPool[i];
      if (!d.live) continue;
      d.t += dt;
      const k = d.t / d.dur;
      if (k >= 1) {
        d.live = false;
        d.m.visible = false;
        continue;
      }
      d.vy -= 1.8 * dt;
      d.m.position.x += d.vx * dt;
      d.m.position.y += d.vy * dt;
      d.m.position.z += d.vz * dt;
      if (d.m.position.y < TOP + 0.006) {
        d.m.position.y = TOP + 0.006;
        d.vy = Math.abs(d.vy) * 0.42;
        d.vx *= 0.68;
        d.vz *= 0.68;
      }
      d.m.rotation.x += d.rx * dt;
      d.m.rotation.y += d.ry * dt;
      const sc = d.s * (1 - smooth(0.65, 1, k));
      d.m.scale.setScalar(Math.max(0.001, sc));
    }
    for (let i = 0; i < frostSpikes.length; i += 1) {
      const f = frostSpikes[i];
      if (!f.live) continue;
      f.t += dt;
      const k = f.t / f.dur;
      if (k >= 1) {
        f.live = false;
        f.m.visible = false;
        continue;
      }
      const up = easeOutBack(clamp(k / 0.16, 0, 1));
      const down = 1 - smooth(0.68, 1, k);
      const s = up * down;
      f.m.scale.set(Math.max(0.001, f.r * s), Math.max(0.001, f.h * s), Math.max(0.001, f.r * s));
    }
    for (let i = dying.length - 1; i >= 0; i -= 1) {
      const e = dying[i];
      e.deathT += dt;
      const dur = e.deathDur || 0.4;
      const k = e.deathT / dur;
      if (k >= 1) {
        if (e.def.boss) {
          const p = e.root.position;
          const y = p.y + e.def.c;
          pillar(p.x, TOP + 0.01, p.z, C.violet);
          shock(p.x, TOP + 0.01, p.z, C.rose, 0.52, 1.1, 0.78);
          shock(p.x, TOP + 0.012, p.z, 0xfff0d0, 0.34, 0.65, 0.68);
          burst(p.x, y, p.z, C.violet, 85, 0.62, 0.03, 1.15, 0.65);
          burst(p.x, y, p.z, 0xffffff, 24, 0.38, 0.02, 0.5, 0.2);
          puff(p.x, TOP + 0.03, p.z, 0x6b5688, 20, 0.09, 1.25, 0.08, 0.08, 0.55);
          spawnDebris(p.x, y, p.z, [0x3b2a4a, C.rose, BONE], 10, 0.55, 1.35);
          for (let c = 0; c < 8; c += 1) coin(p.x + rand(-0.08, 0.08), y + rand(0, 0.06), p.z + rand(-0.08, 0.08));
          addShake(0.0055);
        }
        releaseEnemy(e);
        dying.splice(i, 1);
        continue;
      }
      if (e.def.boss) {
        const p = e.root.position;
        e.mat.emissive.copy(hexColor(k > 0.75 ? 0xffffff : 0xff4080));
        e.mat.emissiveIntensity = 0.8 + Math.sin(e.deathT * 34) * 0.5 + k * 1.4;
        e.body.rotation.x = easeOutCubic(k) * 0.68;
        e.body.rotation.z = Math.sin(e.deathT * 28) * 0.08 * (1 - k * 0.4);
        e.root.position.y = TOP - 0.006 - easeOutCubic(k) * 0.035;
        const stages = [0.25, 0.65, 1.05];
        if (e.deathStage < stages.length && e.deathT >= stages[e.deathStage]) {
          e.deathStage += 1;
          const ox = p.x + rand(-0.06, 0.06);
          const oy = p.y + rand(0.08, 0.26);
          const oz = p.z + rand(-0.06, 0.06);
          flash(ox, oy, oz, C.rose, 0.3, 0.2);
          burst(ox, oy, oz, C.rose, 24, 0.4, 0.02, 0.65, 0.6);
          spawnDebris(ox, oy, oz, [0x3b2a4a, C.rose], 4, 0.4, 1.0);
          shock(ox, TOP + 0.01, oz, C.rose, 0.22, 0.45, 0.75);
          addShake(0.003);
        }
      } else if (e.kind === "bulwark") {
        e.mat.emissive.copy(hexColor(0xff8a3a));
        e.mat.emissiveIntensity = 1.6 * (1 - k);
        e.body.scale.set(
          e.def.scale * (1 + k * 0.25),
          e.def.scale * Math.max(0.08, 1 - k * 1.15),
          e.def.scale * (1 + k * 0.25),
        );
        e.root.scale.setScalar(Math.max(0.001, 1 - smooth(0.55, 1, k)));
      } else if (e.kind === "wisp") {
        e.mat.emissive.copy(hexColor(0xff5a8a));
        e.mat.emissiveIntensity = 1.8 * (1 - k);
        e.root.position.y = Math.max(TOP + 0.005, e.deathY - easeOutCubic(k) * 0.14);
        e.body.rotation.y += dt * 18;
        e.body.rotation.x = k * 1.4;
        e.root.scale.setScalar(Math.max(0.001, 1 - smooth(0.6, 1, k)));
        if (e.deathStage === 0 && e.root.position.y <= TOP + 0.01) {
          e.deathStage = 1;
          burst(e.root.position.x, TOP + 0.015, e.root.position.z, C.rose, 12, 0.28, 0.013, 0.45, 0.5);
        }
      } else {
        // Soldier / Assassin: knockback tumble arc & dissolve.
        e.mat.emissive.copy(hexColor(0xffffff));
        e.mat.emissiveIntensity = 1.6 * (1 - k);
        e.deathVy -= 1.45 * dt;
        e.root.position.x += e.deathVx * dt;
        e.root.position.z += e.deathVz * dt;
        e.root.position.y += e.deathVy * dt;
        if (e.root.position.y < TOP - 0.004) {
          e.root.position.y = TOP - 0.004;
          e.deathVy = Math.abs(e.deathVy) * 0.25;
          e.deathVx *= 0.4;
          e.deathVz *= 0.4;
          if (e.deathStage === 0) {
            e.deathStage = 1;
            puff(e.root.position.x, TOP + 0.008, e.root.position.z, 0xb8a690, 4, 0.032, 0.45, 0.02, 0.025, 0.35);
          }
        }
        e.body.rotation.x = -easeOutCubic(Math.min(1, k * 1.4)) * 1.55;
        e.root.scale.setScalar(Math.max(0.001, 1 - smooth(0.62, 1, k)));
      }
    }
  }

  function tick(dt, camera) {
    const d = dt;
    let timeScale = 1;
    game.time += dt;
    game.intro += dt;
    ambient(dt, game.time);
    portalGem.rotation.y += dt * 1.2;
    portalGem.position.y = 0.27 + Math.sin(game.time * 1.6) * 0.008;
    if (game.slowMo > 0) {
      game.slowMo = Math.max(0, game.slowMo - d);
      timeScale = lerp(1, 0.24, smooth(0, 0.65, game.slowMo));
    }
    const playing = game.state === "build" || game.state === "wave";
    if (playing && !game.paused) {
      let gdt = d * game.speed * timeScale;
      game.matchT += gdt;
      while (gdt > 0) {
        const step = Math.min(gdt, 1 / 30);
        stepGame(step);
        gdt -= step;
      }
    } else if (game.state === "won" || game.state === "lost") {
      stepGame(0);
    }
    stepFx(game.paused ? d * 0.15 : d * lerp(1, 0.55, 1 - timeScale));
    if (game.paused || !playing) for (const e of enemies) animateEnemy(e, 0);
    syncHpBars(camera);
  }
  // Freeze static scene graph nodes and tag permanently-static opaque meshes for
  // SokolThreeRenderer's pre-packed static node cache.
  const freezeTree = (o, markStatic = false) => {
    o.matrixAutoUpdate = false;
    o.updateMatrix();
    if (markStatic && o.isMesh && !o.isInstancedMesh && !o.isSprite) {
      const mat = Array.isArray(o.material) ? o.material[0] : o.material;
      if (mat && !mat.transparent && o.renderOrder === 0) {
        o.userData._sokolStatic = true;
        o._sokolStatic = true;
      }
    }
    for (let i = 0; i < o.children.length; i += 1) freezeTree(o.children[i], markStatic);
  };
  root.matrixAutoUpdate = false;
  world.matrixAutoUpdate = false;
  fxRoot.matrixAutoUpdate = false;
  sun.matrixAutoUpdate = false; sun.updateMatrix();
  sun.target.matrixAutoUpdate = false; sun.target.updateMatrix();
  hemi.matrixAutoUpdate = false; hemi.updateMatrix();
  shadowCatcher.matrixAutoUpdate = false; shadowCatcher.updateMatrix();
  waterfall.matrixAutoUpdate = false; waterfall.updateMatrix();
  stream.matrixAutoUpdate = false; stream.updateMatrix();
  pool.matrixAutoUpdate = false; pool.updateMatrix();
  portal.matrixAutoUpdate = false; portal.updateMatrix();
  portalRune.matrixAutoUpdate = false; portalRune.updateMatrix();
  bastion.matrixAutoUpdate = false; bastion.updateMatrix();
  freezeTree(bastionBody, true);
  for (let i = 0; i < pads.length; i += 1) freezeTree(pads[i].group, true);
  haze.points.matrixAutoUpdate = false; haze.points.updateMatrix();
  glow.points.matrixAutoUpdate = false; glow.points.updateMatrix();
  hpBgInst.matrixAutoUpdate = false; hpBgInst.updateMatrix();
  hpTrailInst.matrixAutoUpdate = false; hpTrailInst.updateMatrix();
  hpFillInst.matrixAutoUpdate = false; hpFillInst.updateMatrix();
  // Freeze static world children (terrain, cliffs, crystals, lanterns, portal shrine).
  const dynamicWorldObjs = new Set([
    fxRoot, portal, bastion, rangeRing, waterfall, stream, pool, shadowCatcher,
    ...shards, ...pads.map((p) => p.group),
  ]);
  for (let i = 0; i < world.children.length; i += 1) {
    const ch = world.children[i];
    if (!dynamicWorldObjs.has(ch) && !ch.isInstancedMesh) {
      freezeTree(ch, true);
      // If every descendant is static opaque (no sprites/transparent meshes), mark the group static too.
      let allStatic = ch.children.length > 0;
      if (allStatic) {
        ch.traverse((d) => {
          if (d !== ch && !d.userData._sokolStatic && (d.isMesh || d.isSprite || d.isPoints)) {
            allStatic = false;
          }
        });
        if (allStatic) {
          ch.userData._sokolStatic = true;
          ch._sokolStatic = true;
        }
      }
    }
  }
  for (let i = 0; i < portal.children.length; i += 1) {
    const ch = portal.children[i];
    if (ch !== vortex && ch !== portalGem && ch !== portalRune) freezeTree(ch, true);
  }

  return {
    root,
    world,
    game,
    pads,
    enemies,
    tick,
    startGame,
    build,
    upgrade,
    sell,
    selectPad,
    clearSel,
    callWave,
    castSkill,
    investOf,
    bastion: BASTION,
    glow,
    haze,
    setGpuAccel,
  };
}
