// os.service.CanyonGuard — Hosts real `three.core.js` CanyonGuardWorld + SokolThreeRenderer 2 MiB SHM stream.

import { host, signal } from "nsh";
import { defineService } from "../../shared/entity";
import { SokolThreeRenderer } from "../../shared/three_sokol";
import type { Sokol3dStatus, SokolBackendId, SokolHwCaps } from "../../shared/sokol3d";
import { CanyonGuardHudState, CanyonGuardWorld, TOWERS, TowerType, WAVES } from "./CanyonGuardScene";

export { TOWERS, WAVES };
export type { CanyonGuardHudState, TowerType };

export interface StageRect {
  x: number;
  y: number;
  w: number;
  h: number;
}

export interface EngineTelemetry {
  fps: number;
  targetFps: number;
  sourceFps: number;
  drawUs: number;
  renderWidth: number;
  renderHeight: number;
  drawMs: number;
  triangles: number;
  trianglesReused: number;
  nodes: number;
  nodesDropped: number;
  nativeFrame: boolean;
  uploadedMeshes: number;
  backend: string;
  backendId: SokolBackendId;
  gpuAccel: boolean;
  gpuDriver: string;
  drawCalls: number;
  hwCaps: SokolHwCaps;
}

export const CAM_PRESETS = [
  { id: 0, label: "全景俯瞰" },
  { id: 1, label: "中路近景" },
  { id: 2, label: "水晶守卫" },
  { id: 3, label: "自动环绕" },
] as const;

export const SHADE_MODES = [
  { id: 0, label: "原版光照" },
  { id: 1, label: "线框网格" },
  { id: 2, label: "法线方向" },
  { id: 3, label: "全息透视" },
] as const;

export function createCanyonGuardService() {
  const world = new CanyonGuardWorld();
  const hud = signal<CanyonGuardHudState>(world.getHudState());
  const telemetry = signal<EngineTelemetry>({
    fps: 0,
    targetFps: 120,
    sourceFps: 0,
    drawUs: 0,
    renderWidth: 0,
    renderHeight: 0,
    drawMs: 0,
    triangles: 0,
    trianglesReused: 0,
    nodes: 0,
    nodesDropped: 0,
    nativeFrame: false,
    uploadedMeshes: 0,
    backend: "Three.js Core + Sokol",
    backendId: "auto",
    gpuAccel: false,
    gpuDriver: "",
    drawCalls: 0,
    hwCaps: {},
  });
  const subId = signal<string | null>(null);
  const highQuality = signal(false);
  const lastRectKey = signal("");

  let renderer: SokolThreeRenderer | null = null;
  let attaching = false;
  let initialStatusSynced = false;
  let simTimer: ReturnType<typeof setInterval> | null = null;
  let pollTimer: ReturnType<typeof setInterval> | null = null;
  let rectProvider: (() => StageRect) | null = null;
  let lastTickMs = Date.now();
  let nextHudMs = 0;
  let lastGpuAccel = false;
  let lastRenderFps = 24;

  let lastHudKey = "";
  const publishHud = (force = true) => {
    const next = world.getHudState();
    if (!force) {
      const r = rectProvider?.();
      const showMinimap = !r || (r.w >= 730 && r.h >= 450);
      const prog = Math.round(next.progress * 64);
      const comboBar = next.combo >= 2 ? Math.round(next.comboTime * 72) : 0;
      const key = `${next.gold}|${next.hp}|${next.wave}|${next.kills}|${next.seconds}|${prog}|${next.combo}|${comboBar}|${next.countdown}|${next.bossHp}|${next.bossMaxHp}|${next.phase}|${next.banner}|${next.paused}|${next.speed}|${next.selectedPad}|${next.focused}|${next.armedSkill}|${next.meteor}|${next.frost}|${next.camPreset}|${next.shadeMode}|${next.autoWave}|${showMinimap ? next.blips.length : 0}`;
      if (!showMinimap && key === lastHudKey) return;
      lastHudKey = key;
    } else {
      lastHudKey = "";
    }
    hud.set(next);
  };

  const sendCmd = async (cmd: string) => {
    const id = subId();
    if (!id) return;
    try {
      await host.call("ewok.subsurface.cmd", { id, cmd });
    } catch {}
  };

  const syncRect = (rect?: StageRect, force = false) => {
    const id = subId();
    if (!id) return;
    const r = rect ?? rectProvider?.();
    if (!r) return;
    const key = `${r.x},${r.y},${r.w},${r.h}`;
    if (!force && key === lastRectKey()) return;
    lastRectKey.set(key);
    if (r.h > 0) {
      world.camera.aspect = r.w / r.h;
      world.camera.updateProjectionMatrix();
    }
    void sendCmd(`rect ${r.x} ${r.y} ${r.w} ${r.h} 1`);
  };

  const renderOnce = () => {
    if (!renderer) return;
    const shadeOverride = world.shadeMode === 0 ? null : world.shadeMode;
    void renderer.render(world.scene, world.camera, {
      bgTop: 0xff152943,
      bgBottom: 0xff152943,
      showGrid: false,
      timeSec: world.getTimeSec(),
      target: world.camTarget,
      shadeOverride,
    });
  };

  const startLoop = () => {
    if (simTimer) return;
    lastTickMs = Date.now();
    nextHudMs = lastTickMs + 160;
    // The native consumer paces at 120 Hz and reads the latest slot. Round
    // down to whole milliseconds so production never caps it at 111 Hz.
    simTimer = setInterval(() => {
      const now = Date.now();
      if (!lastGpuAccel) {
        // On pure-SW CPU rasterizers, pace production ~50% ahead of actual
        // consumer fps so the renderer is never starved while saving ~30% CPU.
        const minMs = Math.max(14, Math.min(26, Math.floor(1000 / Math.max(38, lastRenderFps * 1.5))));
        if (now - lastTickMs < minMs) return;
      }
      const dt = (now - lastTickMs) * 0.001;
      lastTickMs = now;
      world.update(dt);
      renderOnce();
      if (now >= nextHudMs) {
        nextHudMs = now + 500;
        publishHud(false);
      }
    }, Math.floor(1000 / 120));
  };

  const attach = async (getRect: () => StageRect) => {
    rectProvider = getRect;
    if (attaching || subId()) return;
    attaching = true;
    try {
      for (let attempt = 0; attempt < 25; attempt++) {
        if (subId()) return;
        try {
          const r = getRect();
          const att = (await host.call("ewok.subsurface.attach", {
            kind: "three3d",
            underlay: true,
            x: r.x,
            y: r.y,
            width: r.w,
            height: r.h,
          })) as { ok?: boolean; id?: string };
          if (att?.ok && att.id) {
            subId.set(att.id);
            lastRectKey.set(`${r.x},${r.y},${r.w},${r.h}`);
            if (r.h > 0) {
              world.camera.aspect = r.w / r.h;
              world.camera.updateProjectionMatrix();
            }
            renderer = new SokolThreeRenderer(att.id);
            await new Promise((res) => setTimeout(res, 120));
            await sendCmd("scene 6");
            if (highQuality()) await sendCmd("aa 2");
            // Finish static geometry uploads before starting the simulation:
            // otherwise the opening wave advances behind a blank viewport.
            world.update(0);
            await renderer.render(world.scene, world.camera, {
              bgTop: 0xff152943,
              bgBottom: 0xff152943,
              target: world.camTarget,
            });
            startLoop();
            return;
          }
        } catch {}
        await new Promise((res) => setTimeout(res, 100));
      }
    } finally {
      attaching = false;
    }
  };

  const startPolling = () => {
    if (pollTimer) return;
    let lastTelKey = "";
    pollTimer = setInterval(() => {
      const id = subId();
      if (!id) return;
      void (async () => {
        try {
          const st = (await host.call("ewok.subsurface.status", { id })) as Sokol3dStatus;
          if (st?.ok) {
            if (!initialStatusSynced) {
              initialStatusSynced = true;
              syncRect(undefined, true);
            }
            lastGpuAccel = st.gpuAccel ?? false;
            if (typeof st.fps === "number" && st.fps > 0) lastRenderFps = st.fps;
            world.setGpuAccel(lastGpuAccel);
            const nextTel = {
              fps: st.fps ?? 0,
              targetFps: st.targetFps ?? 120,
              sourceFps: st.sourceFps ?? 0,
              drawUs: st.drawUs ?? 0,
              renderWidth: st.renderWidth ?? 0,
              renderHeight: st.renderHeight ?? 0,
              drawMs: st.drawMs ?? 0,
              // WebGLRenderer.info.render.triangles reports submitted primitives.
              triangles: st.trianglesSubmitted ?? st.triangles ?? 0,
              trianglesReused: st.trianglesReused ?? 0,
              nodes: renderer?.stats.nodesSubmitted ?? 0,
              nodesDropped: renderer?.stats.nodesDropped ?? 0,
              nativeFrame: renderer?.stats.nativeFrame ?? false,
              uploadedMeshes: renderer?.stats.uploadedMeshes ?? 0,
              backend: st.backend ?? "Three.js Core + Sokol",
              backendId: st.backendId ?? "auto",
              gpuAccel: st.gpuAccel ?? false,
              gpuDriver: st.gpuDriver ?? "",
              drawCalls: st.drawCalls ?? 0,
              hwCaps: st.hwCaps ?? {},
            };
            const telKey = `${nextTel.fps}|${nextTel.drawMs}|${nextTel.backendId}|${nextTel.renderWidth}|${nextTel.renderHeight}`;
            if (telKey !== lastTelKey) {
              lastTelKey = telKey;
              telemetry.set(nextTel);
            }
          }
        } catch {}
      })();
    }, 1000);
  };

  const dispose = () => {
    if (simTimer) {
      clearInterval(simTimer);
      simTimer = null;
    }
    if (pollTimer) {
      clearInterval(pollTimer);
      pollTimer = null;
    }
    renderer = null;
    const id = subId();
    if (id) {
      subId.set(null);
      void host.call("ewok.subsurface.detach", { id }).catch(() => {});
    }
  };

  return defineService("os.service.CanyonGuard", {
    hud,
    telemetry,
    highQuality,
    cameraState: () => ({ yaw: world.yaw, pitch: world.pitch, distance: world.dist }),
    subId,
    attach,
    startPolling,
    syncRect,
    dispose,
    actions: {
      setBackend: (backend: SokolBackendId) => sendCmd(`backend ${backend}`),
      setHighQuality: (enabled: boolean) => {
        highQuality.set(enabled);
        void sendCmd(enabled ? "aa 2" : "aa 1");
      },
      deselect: () => {
        world.deselect();
        publishHud();
      },
      tap: (u: number, v: number) => {
        world.tap(u, v);
        publishHud();
      },
      arm: (key: "meteor" | "frost") => {
        world.arm(key);
        publishHud();
      },
      selectPad: (index: number) => {
        world.selectPad(index);
        publishHud();
        renderOnce();
      },
      buildTower: (type: TowerType) => {
        const ok = world.buildTower(type);
        publishHud();
        renderOnce();
        return ok;
      },
      upgradeTower: () => {
        const ok = world.upgradeTower();
        publishHud();
        renderOnce();
        return ok;
      },
      sellTower: () => {
        const ok = world.sellTower();
        publishHud();
        renderOnce();
        return ok;
      },
      nextWave: () => {
        const ok = world.startNextWave();
        publishHud();
        return ok;
      },
      toggleSpeed: () => {
        world.toggleSpeed();
        publishHud();
      },
      togglePause: () => {
        world.togglePause();
        publishHud();
      },
      toggleAutoWave: () => {
        world.toggleAutoWave();
        publishHud();
      },
      // Pointer streams can exceed 120 Hz. Let the simulation submit the latest
      // camera once per tick instead of uploading a full scene per input event.
      orbit: (dyaw: number, dpitch: number) => world.orbit(dyaw, dpitch),
      zoom: (delta: number) => world.zoom(delta),
      setCamPreset: (preset: number) => {
        world.setCamPreset(preset);
        publishHud();
        renderOnce();
      },
      cycleShadeMode: () => {
        world.cycleShadeMode();
        publishHud();
        renderOnce();
      },
      reset: (clean = false) => {
        world.reset(clean);
        publishHud();
        renderOnce();
      },
    },
  });
}
