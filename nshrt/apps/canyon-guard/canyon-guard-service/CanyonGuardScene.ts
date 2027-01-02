// NSH host for the WebOS Canyon Guard simulation and its procedural assets.
import { THREE, batchStaticMeshes } from "../../shared/three_sokol";
import { createBattle, TOWERS, WAVES } from "./CanyonBattle";

export { TOWERS, WAVES };
export type TowerType = "ballista" | "prism" | "ember";
export type Skill = "meteor" | "frost";
const TOP = 0.72;
const clamp = (x: number, lo: number, hi: number) => Math.max(lo, Math.min(hi, x));

export interface PadSnapshot {
  index: number;
  x: number;
  z: number;
  towerType: TowerType | null;
  level: number;
  spent: number;
}

export interface CanyonGuardHudState {
  gold: number;
  hp: number;
  maxHp: number;
  wave: number;
  totalWaves: number;
  waveName: string;
  waveSub: string;
  kills: number;
  enemiesAlive: number;
  selectedPad: number;
  pads: PadSnapshot[];
  speed: 1 | 2;
  paused: boolean;
  autoWave: boolean;
  phase: "playing" | "victory" | "defeat";
  banner: string;
  bossHp: number;
  bossMaxHp: number;
  camPreset: number;
  shadeMode: number;
  armedSkill: Skill | null;
  meteor: number;
  frost: number;
  countdown: number;
  seconds: number;
  progress: number;
  combo: number;
  comboTime: number;
  focused: boolean;
  blips: { x: number; z: number }[];
}

export class CanyonGuardWorld {
  public readonly scene = new THREE.Scene();
  public readonly camera = new THREE.PerspectiveCamera(42, 16 / 10, 0.08, 40);
  public readonly camTarget = new THREE.Vector3(0, TOP - 0.14, 0.04);

  // Orbit camera parameters
  public yaw = 0.68;
  public pitch = 0.62;
  public dist = 2.78;
  public camPreset = 0;
  public autoSpin = false;
  public shadeMode = 0;

  private foliage: THREE.Mesh[] = [];
  private freeFoliage: THREE.Mesh[] = [];
  private gpuAccel = false;
  private message = "";
  private messageTime = 0;
  private battle = createBattle((msg: string) => {
    this.message = msg;
    this.messageTime = 2.4;
  });
  private selectedPad = 4;

  constructor() {
    const { world, root, game } = this.battle;
    batchStaticMeshes(world);
    world.traverse((mesh) => {
      if (mesh.material?.userData?.wind) {
        mesh.matrixAutoUpdate = false;
        this.foliage.push(mesh);
        if (!mesh.castShadow) this.freeFoliage.push(mesh);
      }
    });
    // Spatial host fill after the widget's 0.38 hemisphere attenuation.
    const fillLight = new THREE.HemisphereLight(0xfffaff, 0x9797b0, 1.65 * 0.38);
    fillLight.matrixAutoUpdate = false;
    fillLight.updateMatrix();
    this.scene.matrixAutoUpdate = false;
    this.scene.add(root, fillLight);
    this.scene.updateMatrixWorld(true);
    game.autoWave = true;
    this.battle.setGpuAccel?.(this.gpuAccel);
    this.reset();
    this.setCamPreset(0);
  }

  public reset(clean = false) {
    const { game, startGame, pads, build, callWave, glow, haze } = this.battle;
    startGame();
    game.fireworks = 0;
    game.waveDone = game.waveTotal = 0;
    glow.clear();
    haze.clear();
    if (clean) {
      this.selectPad(1);
    } else {
      // Match the three-tower showcase without changing clean-game prices.
      game.gold = 560;
      build(pads[0], "ember");
      build(pads[1], "ballista");
      build(pads[4], "prism");
      this.selectedPad = 4;
      callWave();
    }
  }

  public selectPad(index: number) {
    const { game, pads, selectPad, clearSel } = this.battle;
    if (!Number.isInteger(index) || !pads[index]) return;
    this.selectedPad = index;
    game.armedSkill = null;
    clearSel();
    if (pads[index].tower) game.focus = pads[index].tower;
    else selectPad(pads[index]);
  }

  public arm(key: Skill) {
    const { game } = this.battle;
    if (game.skills[key] > 0 || game.paused || !["wave", "build"].includes(game.state)) return;
    game.armedSkill = game.armedSkill === key ? null : key;
  }

  public deselect() {
    this.battle.clearSel();
    this.battle.game.armedSkill = null;
  }

  public tap(u: number, v: number) {
    const { world, game, pads, castSkill, clearSel } = this.battle;
    const ray = new THREE.Raycaster();
    this.camera.updateMatrixWorld();
    world.updateMatrixWorld(true);
    ray.setFromCamera(new THREE.Vector2(u * 2 - 1, 1 - v * 2), this.camera);
    const point = ray.ray.intersectPlane(new THREE.Plane(new THREE.Vector3(0, 1, 0), -TOP), new THREE.Vector3());
    if (!point) return;
    world.worldToLocal(point);
    if (game.armedSkill) {
      if (!game.paused && Math.hypot(point.x, point.z) <= 1.15) castSkill(game.armedSkill, point.x, point.z);
      else game.armedSkill = null;
      return;
    }
    const hits = ray.intersectObjects(
      pads.flatMap((p) => (p.tower ? [p.group, p.tower.group] : [p.group])),
      true,
    );
    const hit = hits.find((h) => h.object.userData.pick?.pad)?.object.userData.pick.pad;
    const pad = hit || pads.find((p) => Math.hypot(point.x - p.x, point.z - p.z) < 0.11);
    if (pad) this.selectPad(pad.index);
    else clearSel();
  }

  public buildTower(type: TowerType) {
    return this.battle.build(this.battle.pads[this.selectedPad], type);
  }
  public upgradeTower() {
    const t = this.battle.pads[this.selectedPad].tower;
    if (!t) return false;
    const level = t.level;
    this.battle.upgrade(t);
    return t.level !== level;
  }
  public sellTower() {
    const pad = this.battle.pads[this.selectedPad];
    if (!pad.tower) return false;
    this.battle.sell(pad.tower);
    this.selectPad(this.selectedPad);
    return true;
  }
  public startNextWave() {
    if (this.battle.game.state !== "build") return false;
    this.battle.callWave();
    return true;
  }
  public togglePause() {
    const g = this.battle.game;
    g.paused = !g.paused;
  }
  public toggleSpeed() {
    const g = this.battle.game;
    g.speed = g.speed === 1 ? 2 : 1;
  }
  public toggleAutoWave() {
    const g = this.battle.game;
    g.autoWave = !g.autoWave;
  }
  public getTimeSec() {
    return this.battle.game.time;
  }
  public setGpuAccel(gpu: boolean) {
    this.gpuAccel = gpu;
    this.battle.setGpuAccel?.(gpu);
  }

  public update(rawDt: number) {
    const dt = clamp(rawDt, 0, 0.1);
    this.messageTime -= dt;
    if (this.autoSpin) {
      this.yaw += dt * 0.2;
      this.updateCamera();
    }
    this.battle.tick(dt, this.camera);
    // Shear the static batches around the ground plane without re-uploading
    // geometry; the same matrix drives lighting and the shadow pass.
    // On pure-SW CPU rasterizers, keep shadow-casting trees/bushes static so
    // they stay in the static shadow map & vertex cache, while grass still sways.
    const tBase = this.getTimeSec() * 1.8;
    const foliage = this.gpuAccel ? this.foliage : this.freeFoliage;
    for (let i = 0; i < foliage.length; i++) {
      const m = foliage[i];
      const t = tBase + i * 1.27;
      const sway = m.material.userData.wind * (Math.sin(t) + 0.3 * Math.sin(2.3 * t)) * 0.28;
      m.matrix.elements[4] = sway;
      m.matrix.elements[12] = -TOP * sway;
      m.matrixWorldNeedsUpdate = true;
    }
  }

  public orbit(dyaw: number, dpitch: number): void {
    if (!Number.isFinite(dyaw) || !Number.isFinite(dpitch) || (!dyaw && !dpitch)) return;
    this.autoSpin = false;
    this.camPreset = -1;
    this.yaw += dyaw;
    this.pitch = clamp(this.pitch + dpitch, 0.25, 1.38);
    this.updateCamera();
  }

  public zoom(delta: number): void {
    if (!Number.isFinite(delta) || !delta) return;
    if (!this.autoSpin) this.camPreset = -1;
    this.dist = clamp(this.dist + delta, 1.45, 4.4);
    this.updateCamera();
  }

  public setCamPreset(preset: number): void {
    if (!Number.isInteger(preset) || preset < 0 || preset > 3) return;
    this.camPreset = preset;
    this.autoSpin = false;
    if (preset === 0) {
      this.yaw = 0.68;
      this.pitch = 0.62;
      this.dist = 2.78;
      this.camTarget.set(0, TOP - 0.14, 0.04);
    } else if (preset === 1) {
      this.yaw = 1.05;
      this.pitch = 0.44;
      this.dist = 1.88;
      this.camTarget.set(-0.08, TOP + 0.08, 0.08);
    } else if (preset === 2) {
      this.yaw = -0.58;
      this.pitch = 0.56;
      this.dist = 1.72;
      this.camTarget.set(this.battle.bastion.x * 0.65, TOP + 0.1, this.battle.bastion.z * 0.65);
    } else if (preset === 3) {
      this.autoSpin = true;
      this.pitch = 0.64;
      this.dist = 2.55;
      this.camTarget.set(0, TOP + 0.02, 0);
    }
    this.updateCamera();
  }

  public cycleShadeMode(): void {
    this.shadeMode = (this.shadeMode + 1) % 4;
  }

  public updateCamera(): void {
    const cp = Math.cos(this.pitch);
    const sp = Math.sin(this.pitch);
    this.camera.position.set(
      this.camTarget.x + Math.sin(this.yaw) * cp * this.dist,
      this.camTarget.y + sp * this.dist,
      this.camTarget.z + Math.cos(this.yaw) * cp * this.dist,
    );
    this.camera.lookAt(this.camTarget);
    this.camera.updateMatrix();
    this.camera.updateMatrixWorld(true);
  }

  public getHudState(): CanyonGuardHudState {
    const { game: g, pads, enemies, investOf } = this.battle;
    const w = WAVES[Math.max(0, g.wave - 1)];
    return {
      gold: g.gold,
      hp: g.lives,
      maxHp: 20,
      wave: g.wave,
      totalWaves: WAVES.length,
      waveName: g.wave ? w.name : "备战",
      waveSub: w.sub,
      kills: g.kills,
      enemiesAlive: enemies.length + g.queue.length,
      selectedPad: this.selectedPad,
      pads: pads.map((p) => ({
        index: p.index,
        x: p.x,
        z: p.z,
        towerType: p.tower?.type ?? null,
        level: p.tower?.level ?? 0,
        spent: p.tower ? investOf(p.tower) : 0,
      })),
      speed: g.speed,
      paused: g.paused,
      autoWave: g.autoWave,
      phase: g.state === "won" ? "victory" : g.state === "lost" ? "defeat" : "playing",
      banner: this.messageTime > 0 || g.state === "won" || g.state === "lost" ? this.message : "",
      bossHp: Math.ceil(g.boss?.hp ?? 0),
      bossMaxHp: g.boss?.maxHp ?? 0,
      camPreset: this.camPreset,
      shadeMode: this.shadeMode,
      armedSkill: g.armedSkill,
      meteor: Math.ceil(g.skills.meteor),
      frost: Math.ceil(g.skills.frost),
      countdown: g.state === "build" ? Math.ceil(g.countdown) : 0,
      seconds: Math.floor(g.matchT),
      progress: g.waveDone / Math.max(1, g.waveTotal),
      combo: g.combo,
      comboTime: g.comboT / g.comboMaxT,
      focused: !!(g.focus || g.selPad),
      blips: enemies.map((e) => ({ x: e.root.position.x, z: e.root.position.z })),
    };
  }
}
