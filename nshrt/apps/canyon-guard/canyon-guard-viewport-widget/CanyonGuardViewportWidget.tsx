// os.widget.CanyonGuardViewport — MOBA 3D Floating Canyon Tower-Defense Viewport & Tactical HUD.

import { Image, cleanup, effect, signal, Text, View } from "nsh";
import { Button } from "nsh/base";
import { useEntityControl } from "../../shared/control";
import { type EmbeddedComponentProps } from "../../shared/embed";
import { createResponsive } from "../../shared/responsive";
import {
  CAM_PRESETS,
  createCanyonGuardService,
  SHADE_MODES,
  TOWERS,
  TowerType,
} from "../canyon-guard-service/CanyonGuardService";

import { ICON } from "./CanyonIcons";
import { mapGestures } from "./MapGestures";

const svg = (s: string) =>
  `data:image/svg+xml,${encodeURIComponent(s.replace("<svg ", '<svg xmlns="http://www.w3.org/2000/svg" '))}`;
const ICON_SRC = Object.fromEntries(
  (Object.keys(ICON) as (keyof typeof ICON)[]).map((k) => [k, svg(ICON[k])]),
) as Record<keyof typeof ICON, string>;
const UP_BG_SRC = svg(`<svg viewBox="0 0 80 80"><defs><radialGradient id="gold" cx=".46" cy=".32" r=".68">
          <stop stop-color="#ffefae"/><stop offset=".68" stop-color="#f8c65d"/>
          <stop offset="1" stop-color="#c48021"/></radialGradient></defs>
          <circle cx="40" cy="40" r="39" fill="url(#gold)" stroke="#ffe498" stroke-width="2"/></svg>`);
const glyph = (key: keyof typeof ICON, size: number) => (
  <Image src={ICON_SRC[key]} style={{ width: size, height: size }} />
);
const mapSrc = svg(`<svg viewBox="0 0 88 88">
  <circle cx="44" cy="44" r="41" fill="#34623b" stroke="#9f9558"/>
  <path d="M10 38 Q34 10 45 29 C57 45 12 45 27 64 S58 62 60 48 Q66 30 69 46" stroke="#f1d3a2" stroke-width="4" stroke-linecap="round" fill="none"/>
  <path d="M10 32l5 6-5 6-5-6z" fill="#ff4354" stroke="#ffffff"/>
  <path d="M70 46l5 6-5 6-5-6z" fill="#55baff" stroke="#ffffff"/>
  <circle cx="61" cy="15" r="4" fill="#59d2ff"/>
</svg>`);
const panel = {
  backgroundColor: "rgba(11,22,48,0.94)",
  borderColor: "#a89160",
  borderWidth: 1,
  borderRadius: 13,
} as const;
const row = { flexDirection: "row", alignItems: "center", justifyContent: "center", gap: 7 } as const;
const title = { color: "#f6d38b", fontSize: 15, fontWeight: "700" } as const;
const caption = { color: "#bed0e6", fontSize: 12 } as const;

const HUD = { gold: "#f5c45a", text: "#eef5ff", secondary: "#8eb2d8", rose: "#ff465e" } as const;

export interface CanyonGuardParams {
  offsetX?: number;
  offsetY?: number;
}

export function CanyonGuardViewportWidget(props: EmbeddedComponentProps<CanyonGuardParams> = {}) {
  const svc = createCanyonGuardService();
  const offsetX = signal(typeof props?.params?.offsetX === "number" ? props.params.offsetX : 0);
  const offsetY = signal(typeof props?.params?.offsetY === "number" ? props.params.offsetY : 0);
  const showInspector = signal(false);
  const controls = signal(false);
  const computeStageRect = () => ({
    x: Math.round(offsetX()),
    y: Math.round(offsetY()),
    w: Math.max(180, Math.round(vp.width())),
    h: Math.max(140, Math.round(vp.height())),
  });
  const vp = createResponsive({
    defaultWidth: 1080,
    defaultHeight: 680,
    onChange: () => svc.syncRect(computeStageRect()),
  });

  const ctrl = useEntityControl({
    entityId: "os.widget.CanyonGuardViewport",
    entityType: "widget",
    getState: () => {
      const h = svc.hud();
      const t = svc.telemetry();
      return {
        gold: h.gold,
        hp: h.hp,
        wave: h.wave,
        kills: h.kills,
        selectedPad: h.selectedPad,
        fps: t.fps,
        targetFps: t.targetFps,
        sourceFps: t.sourceFps,
        drawUs: t.drawUs,
        renderWidth: t.renderWidth,
        renderHeight: t.renderHeight,
        drawMs: t.drawMs,
        backendId: t.backendId,
        gpuAccel: t.gpuAccel,
        gpuDriver: t.gpuDriver,
        drawCalls: t.drawCalls,
        hwCaps: t.hwCaps,
        triangles: t.triangles,
        trianglesReused: t.trianglesReused,
        nodes: t.nodes,
        nodesDropped: t.nodesDropped,
        nativeFrame: t.nativeFrame,
        meshes: t.uploadedMeshes,
        selectedTower: h.pads[h.selectedPad]?.towerType,
        camPreset: h.camPreset,
        ...svc.cameraState(),
        antialias: svc.highQuality() ? "ssaa4x" : "edge",
        paused: h.paused,
        armedSkill: h.armedSkill,
        frost: h.frost,
        meteor: h.meteor,
      };
    },
    controlParams: [
      { key: "selectPad", description: "Select rune build pad (0..11)" },
      { key: "buildTower", description: "Build tower (ballista | prism | ember) on selected pad" },
      { key: "upgradeTower", description: "Upgrade tower on selected pad" },
      { key: "sellTower", description: "Sell tower on selected pad" },
      { key: "nextWave", description: "Start next enemy wave" },
      { key: "orbit", description: "Orbit camera by (dyaw, dpitch)" },
      { key: "setCamPreset", description: "Camera preset (0..3)" },
      { key: "antialias", description: "Set antialiasing (value=edge | ssaa4x)" },
      { key: "backend", description: "Request renderer (value=auto | webgpu | vulkan | gles3 | metal | neon)" },
      { key: "togglePause", description: "Pause or resume" },
      { key: "toggleSpeed", description: "Switch simulation speed" },
      { key: "zoom", description: "Zoom by delta" },
      { key: "reset", description: "Reset match" },
    ],
    control: (action, payload) => {
      if (action === "backend") {
        const value = payload.value === "neon" ? "sw" : payload.value;
        if (value !== "auto" && value !== "sw" && value !== "webgpu" &&
            value !== "vulkan" && value !== "gles3" && value !== "metal") {
          return { ok: false, error: "unknown renderer" };
        }
        const t = svc.telemetry();
        if (!svc.subId() || t.backendId === "auto") return { ok: false, error: "renderer not ready" };
        if (value !== "auto" && value !== "sw" && !t.hwCaps[value]) {
          return { ok: false, error: `${value} unavailable` };
        }
        if (value === t.backendId) return { ok: true, changed: false };
        void svc.actions.setBackend(value);
        return { ok: true, requested: value };
      }
      if (action === "antialias") {
        if (payload.value !== "edge" && payload.value !== "ssaa4x") {
          return { ok: false, error: "expected edge or ssaa4x" };
        }
        const high = payload.value === "ssaa4x";
        const changed = high !== svc.highQuality();
        if (changed) svc.actions.setHighQuality(high);
        return { ok: true, changed };
      }
      if (action === "selectPad") {
        const idx = typeof payload.index === "number" ? payload.index : Number(payload.value ?? 0);
        svc.actions.selectPad(idx);
        return { ok: true, changed: true };
      }
      if (action === "buildTower") {
        const kind = String(payload.type ?? payload.value ?? "ballista") as TowerType;
        if (kind === "ballista" || kind === "prism" || kind === "ember") {
          const built = svc.actions.buildTower(kind);
          return { ok: built, changed: built };
        }
        return { ok: false, error: "invalid tower type" };
      }
      if (action === "upgradeTower") {
        const ok = svc.actions.upgradeTower();
        return { ok, changed: ok };
      }
      if (action === "sellTower") {
        const ok = svc.actions.sellTower();
        return { ok, changed: ok };
      }
      if (action === "nextWave") {
        const ok = svc.actions.nextWave();
        return { ok, changed: ok };
      }
      if (action === "orbit") {
        const dyaw = typeof payload.dyaw === "number" ? payload.dyaw : 0.25;
        const dpitch = typeof payload.dpitch === "number" ? payload.dpitch : 0;
        svc.actions.orbit(dyaw, dpitch);
        return { ok: true, changed: true };
      }
      if (action === "togglePause") svc.actions.togglePause();
      else if (action === "toggleSpeed") svc.actions.toggleSpeed();
      else if (action === "setCamPreset") svc.actions.setCamPreset(Number(payload.index ?? 0));
      else if (action === "zoom") svc.actions.zoom(Number(payload.delta ?? 0));
      else if (action === "reset") {
        svc.actions.reset(Boolean(payload.clean));
        return { ok: true, changed: true };
      } else return { ok: false, error: `unknown action '${action}'` };
      return { ok: true, changed: true };
    },
  });

  let lastStateKey = "";
  effect(() => {
    const h = svc.hud();
    const key = `${h.gold}|${h.hp}|${h.wave}|${h.kills}|${h.selectedPad}|${h.paused}|${h.phase}|${h.camPreset}|${h.armedSkill}`;
    if (key === lastStateKey) return;
    lastStateKey = key;
    ctrl.publishState();
  });

  const bootTimer = setTimeout(() => {
    void (async () => {
      await svc.attach(computeStageRect);
    })();
    svc.startPolling();
  }, 0);

  cleanup(() => {
    clearTimeout(bootTimer);
    svc.dispose();
  });

  const a = svc.actions;
  const gestures = mapGestures(computeStageRect, {
    orbit: a.orbit,
    zoom: a.zoom,
    tap(u, v) {
      a.tap(u, v);
      controls.set(false);
      showInspector.set(false);
    },
  });
  const chip = (label: string, run: () => void, active = false) => (
    <Button
      onPress={run}
      hoverStyle={{ backgroundColor: "#284470" }}
      style={{
        ...panel,
        ...row,
        minWidth: 34,
        height: 32,
        paddingHorizontal: 9,
        borderRadius: 18,
        backgroundColor: active ? "#654422" : "#101e39",
      }}
    >
      <Text style={{ fontSize: 12, color: active ? "#ffdf91" : "#f6e7c4" }}>{label}</Text>
    </Button>
  );
  const circle = (
    icon: keyof typeof ICON,
    run: () => void,
    size: number,
    color: string,
    active = false,
    cd = 0,
  ) => (
    <Button
      onPress={run}
      hoverStyle={{ backgroundColor: active ? "#ffe7a0" : "#284470" }}
      style={{
        ...panel,
        ...row,
        width: size,
        height: size,
        borderRadius: size / 2,
        borderWidth: 2,
        borderColor: color,
        backgroundColor: active ? "#f5c45a" : "#132448",
        opacity: cd ? 0.68 : 1,
      }}
    >
      {icon === "up" && (
        <Image
          src={UP_BG_SRC}
          style={{ position: "absolute", width: size - 4, height: size - 4 }}
        />
      )}
      {cd ? <Text style={title}>{`${cd}s`}</Text> : glyph(icon, Math.round(size * (icon === "up" ? 0.43 : 0.59)))}
    </Button>
  );
  return (
    <View onLayout={vp.onLayout} style={{ flex: 1, width: "100%", height: "100%" }}>
      <View
        style={{ position: "absolute", left: 0, right: 0, top: 0, bottom: 0 }}
        onTouchStart={gestures.onTouchStart}
        onTouchMove={gestures.onTouchMove}
        onTouchEnd={gestures.onTouchEnd}
        onTouchCancel={gestures.onTouchCancel}
        onWheel={gestures.onWheel}
      />
      {() => {
        const h = svc.hud(),
          width = vp.width(),
          height = vp.height();
        const small = width < 730 || height < 450;
        const tiny = width < 540;
        const sel = h.pads[h.selectedPad];
        const tower = sel?.towerType ? TOWERS[sel.towerType] : null;
        const up = tower && sel.level < 3 ? tower.up[sel.level - 1] : 0;
        const statW = small ? 206 : 268;
        const bottomInset = small ? 12 : Math.min(98, Math.round(height * 0.14));
        const skillSize = small ? 40 : 60;
        const time = `${String(Math.floor(h.seconds / 60)).padStart(2, "0")}:${String(h.seconds % 60).padStart(2, "0")}`;
        const status =
          h.phase === "victory"
            ? "胜利"
            : h.phase === "defeat"
              ? "失败"
              : h.paused
                ? "已暂停"
                : h.armedSkill
                  ? "选择施法位置"
                  : h.banner;
        return (
          <View style={{ pointerEvents: "box-none", position: "absolute", left: 0, right: 0, top: 0, bottom: 0 }}>
            {!small && (
              <View style={{ ...panel, ...row, position: "absolute", top: 10, left: 12, width: 96, height: 96 }}>
                <Image src={mapSrc} style={{ width: 84, height: 84 }} />
                {h.pads.map((p) => (
                  <View
                    key={`pad-${p.index}`}
                    style={{
                      position: "absolute",
                      left: 44 + p.x * 34,
                      top: 44 + p.z * 34,
                      width: 7,
                      height: 7,
                      borderRadius: 4,
                      borderWidth: 1,
                      borderColor: p.towerType ? "#fff2bd" : "#89b6d7",
                      backgroundColor: p.towerType ? "#ffbd44" : "#32584d",
                    }}
                  />
                ))}
                {h.blips.map((p, i) => (
                  <View
                    key={i}
                    style={{
                      position: "absolute",
                      left: 45 + p.x * 34,
                      top: 45 + p.z * 34,
                      width: 5,
                      height: 5,
                      borderRadius: 3,
                      backgroundColor: "#ff5454",
                    }}
                  />
                ))}
              </View>
            )}
            <View
              style={{
                ...panel,
                ...row,
                position: "absolute",
                left: Math.round((width - statW) / 2),
                top: 9,
                width: statW,
                height: 48,
                gap: small ? 6 : 8,
              }}
            >
              {glyph("sword", 18)}
              <Text style={{ ...title, fontSize: 19, color: "#8fd0ff" }}>{String(h.kills)}</Text>
              {!small && <Text style={{ ...caption, fontSize: 10 }}>{"击\n败"}</Text>}
              <View
                style={{
                  alignItems: "center",
                  gap: 2,
                  width: small ? 78 : 98,
                  borderLeftWidth: 1,
                  borderRightWidth: 1,
                  borderColor: "#4c4c58",
                }}
              >
                <Text style={{ ...title, fontSize: 13 }}>
                  {h.wave ? `第 ${h.wave}/${h.totalWaves} 波` : "备战"}
                </Text>
                <Text style={caption}>{time}</Text>
                <View style={{ width: 64, height: 3, borderRadius: 2, backgroundColor: "#35425e" }}>
                  <View
                    style={{
                      width: Math.round(64 * h.progress),
                      height: 3,
                      borderRadius: 2,
                      backgroundColor: HUD.gold,
                    }}
                  />
                </View>
              </View>
              {!small && <Text style={{ ...caption, fontSize: 10 }}>{"水\n晶"}</Text>}
              <Text style={{ ...title, fontSize: 19, color: "#ff868a" }}>{String(h.hp)}</Text>
              {glyph("crystal", 17)}
            </View>
            {h.combo >= 2 && !status && !h.bossMaxHp && !tiny && (
              <View
                style={{
                  ...panel,
                  position: "absolute",
                  top: 58,
                  left: width / 2 - 46,
                  width: 92,
                  height: 34,
                  alignItems: "center",
                  justifyContent: "center",
                  gap: 3,
                  pointerEvents: "none",
                }}
              >
                <Text style={title}>{`${h.combo} 连杀`}</Text>
                <View
                  style={{
                    width: Math.round(72 * h.comboTime),
                    height: 3,
                    backgroundColor: "#ff9652",
                    borderRadius: 2,
                  }}
                />
              </View>
            )}
            <View
              style={{
                ...panel,
                ...row,
                position: "absolute",
                right: 11,
                top: 9,
                height: 32,
                paddingHorizontal: 10,
                borderRadius: 18,
              }}
            >
              {glyph("coin", 20)}
              <Text style={{ ...title, fontSize: 17 }}>{String(h.gold)}</Text>
            </View>
            <View style={{ ...row, position: "absolute", top: tiny ? 65 : 50, right: 11, gap: 5 }}>
              {chip(`${h.speed}×`, a.toggleSpeed, h.speed === 2)}
              {circle(h.paused ? "play" : "pause", a.togglePause, 32, "#967c55")}
              {chip(
                "镜头",
                () => {
                  controls.set(!controls());
                  showInspector.set(false);
                },
                controls(),
              )}
              {!tiny &&
                chip(
                  "塔位",
                  () => {
                    showInspector.set(!showInspector());
                    controls.set(false);
                  },
                  showInspector(),
                )}
            </View>
            {h.countdown > 0 && (
              <View style={{ position: "absolute", top: small ? 10 : 114, left: 12 }}>
                {chip(`出兵 ${h.countdown}s`, a.nextWave, true)}
              </View>
            )}
            {!!status && !controls() && !showInspector() && (
              <View
                style={{
                  ...row,
                  pointerEvents: "none",
                  position: "absolute",
                  top: small ? 105 : 76,
                  left: 0,
                  right: 0,
                }}
              >
                <View
                  style={{
                    ...panel,
                    ...row,
                    paddingHorizontal: small ? 12 : 30,
                    height: small ? 32 : 42,
                    backgroundColor: h.paused ? "#102039" : "rgba(113,31,39,0.88)",
                  }}
                >
                  <Text style={{ ...title, fontSize: small ? 14 : 20 }}>{status}</Text>
                </View>
              </View>
            )}
            {h.bossMaxHp > 0 && !status && (
              <View
                style={{ ...panel, position: "absolute", top: 66, left: width / 2 - 104, width: 208, padding: 6 }}
              >
                <Text style={title}>{`暴君  ${h.bossHp} / ${h.bossMaxHp}`}</Text>
                <View
                  style={{
                    height: 4,
                    width: Math.round((194 * h.bossHp) / h.bossMaxHp),
                    backgroundColor: HUD.rose,
                  }}
                />
              </View>
            )}
            <View
              style={{
                position: "absolute",
                bottom: bottomInset,
                left: 18,
                gap: small ? 6 : 9,
                alignItems: "center",
              }}
            >
              {(["meteor", "frost"] as const).map((k) => (
                <View key={k} style={{ alignItems: "center", gap: 3 }}>
                  {circle(
                    k,
                    () => a.arm(k),
                    skillSize,
                    k === "meteor" ? "#ffa451" : "#90defb",
                    h.armedSkill === k,
                    h[k],
                  )}
                  {!small && (
                    <Text style={{ ...caption, color: "#ffe5ac" }}>{k === "meteor" ? "陨石" : "冰霜"}</Text>
                  )}
                </View>
              ))}
            </View>
            {h.focused && !h.armedSkill && !showInspector() && !controls() && h.phase === "playing" && (
              <View
                style={{
                  pointerEvents: "box-none",
                  position: "absolute",
                  left: small ? 70 : 103,
                  right: 15,
                  bottom: bottomInset,
                  flexDirection: "row",
                  alignItems: "flex-end",
                  justifyContent: "space-between",
                }}
              >
                {tower && sel.towerType ? (
                  <View style={{ ...panel, width: small ? 155 : 290, padding: small ? 9 : 14, gap: 9 }}>
                    <View style={{ ...row, justifyContent: "flex-start" }}>
                      <View
                        style={{
                          ...row,
                          ...panel,
                          width: small ? 32 : 47,
                          height: small ? 32 : 47,
                          backgroundColor: "#1c3765",
                        }}
                      >
                        {glyph(sel.towerType, small ? 30 : 40)}
                      </View>
                      <View style={{ gap: 3 }}>
                        <Text style={title}>{`${tower.name}   Lv ${sel.level}`}</Text>
                        {!small && <Text style={caption}>{`${tower.en} · 已投入 ${sel.spent} 金`}</Text>}
                      </View>
                    </View>
                    {!small && (
                      <View style={{ ...row, justifyContent: "flex-start" }}>
                        {[
                          ["伤害", tower.dmg],
                          ["射程", tower.range],
                          ["攻速", tower.rate],
                        ].map(([label, values]) => {
                          const value = (i: number) =>
                            label === "射程"
                              ? Math.round(values[i] * 100)
                              : label === "攻速"
                                ? `${(1 / values[i]).toFixed(1)}/s`
                                : values[i];
                          return (
                            <View
                              key={String(label)}
                              style={{ flex: 1, padding: 7, gap: 3, backgroundColor: "#202f4a", borderRadius: 7 }}
                            >
                              <Text style={caption}>{String(label)}</Text>
                              <View style={{ ...row, gap: 3, justifyContent: "flex-start" }}>
                                <Text style={{ color: HUD.text, fontWeight: "700", fontSize: 14 }}>
                                  {String(value(sel.level - 1))}
                                </Text>
                                {!!up && label !== "攻速" && (
                                  <Text style={{ color: "#81e2a3", fontSize: 12 }}>{`›${value(sel.level)}`}</Text>
                                )}
                              </View>
                            </View>
                          );
                        })}
                      </View>
                    )}
                    <Text style={caption}>{tower.desc}</Text>
                  </View>
                ) : (
                  <View style={{ ...panel, ...row, padding: 8, gap: tiny ? 5 : 12 }}>
                    {(["ballista", "prism", "ember"] as const).map((k) => (
                      <View key={k} style={{ alignItems: "center", gap: 4 }}>
                        {circle(
                          k,
                          () => a.buildTower(k),
                          small ? 43 : 62,
                          h.gold >= TOWERS[k].cost ? HUD.gold : "#586379",
                        )}
                        <Text
                          style={{ ...caption, color: h.gold >= TOWERS[k].cost ? HUD.gold : HUD.secondary }}
                        >{`${TOWERS[k].name} ${TOWERS[k].cost}`}</Text>
                      </View>
                    ))}
                  </View>
                )}
                <View style={{ alignItems: "flex-end", gap: 10 }}>
                  {circle("close", a.deselect, small ? 30 : 42, "#ad8646")}
                  {tower && (
                    <View style={row}>
                      <View style={{ alignItems: "center", gap: 5 }}>
                        {circle("sell", a.sellTower, small ? 42 : 58, "#ad8646")}
                        <Text style={{ ...title, fontSize: 12 }}>{`出售 +${Math.round(sel.spent * 0.65)}`}</Text>
                      </View>
                      {!!up && (
                        <View style={{ alignItems: "center", gap: 5 }}>
                          {circle(
                            "up",
                            a.upgradeTower,
                            small ? 52 : 76,
                            h.gold >= up ? "#fff2ba" : "#987749",
                            true,
                          )}
                          <Text style={title}>{`升级 ${up}`}</Text>
                        </View>
                      )}
                    </View>
                  )}
                </View>
              </View>
            )}
            {(controls() || showInspector()) && (
              <View
                style={{
                  ...panel,
                  position: "absolute",
                  right: 10,
                  top: tiny ? 102 : 90,
                  padding: 10,
                  gap: 8,
                  width: tiny ? 306 : 346,
                }}
              >
                {controls() ? (
                  <View style={{ gap: 8 }}>
                    <Text style={caption}>拖动旋转视角 · 滚轮或双指捏合缩放</Text>
                    <View style={row}>
                      {CAM_PRESETS.map((cp) => chip(cp.label, () => a.setCamPreset(cp.id), h.camPreset === cp.id))}
                    </View>
                    <View style={row}>
                      {chip("←", () => a.orbit(-0.25, 0))}
                      {chip("→", () => a.orbit(0.25, 0))}
                      {chip("↑", () => a.orbit(0, 0.14))}
                      {chip("↓", () => a.orbit(0, -0.14))}
                      {chip("+", () => a.zoom(-0.25))}
                      {chip("−", () => a.zoom(0.25))}
                    </View>
                    <View style={row}>
                      {chip(SHADE_MODES[h.shadeMode].label, a.cycleShadeMode)}
                      {chip(h.autoWave ? "自动出兵" : "手动出兵", a.toggleAutoWave)}
                      {chip("空白开局", () => {
                        a.reset(true);
                        controls.set(false);
                      })}
                    </View>
                    <View style={row}>
                      {chip("边缘平滑", () => a.setHighQuality(false), !svc.highQuality())}
                      {chip("高清 4×", () => a.setHighQuality(true), svc.highQuality())}
                      <Text style={caption}>{`${svc.telemetry().fps} 帧/秒 · ${svc.telemetry().drawMs}ms`}</Text>
                    </View>
                  </View>
                ) : (
                  <View style={{ ...row, flexWrap: "wrap" }}>
                    {h.pads.map((p) =>
                      chip(
                        p.towerType ? `${TOWERS[p.towerType].name}${p.level}` : `#${p.index + 1}`,
                        () => {
                          a.selectPad(p.index);
                          showInspector.set(false);
                        },
                        sel.index === p.index,
                      ),
                    )}
                  </View>
                )}
              </View>
            )}
            {(h.phase !== "playing" || h.paused) && (
              <View style={{ ...row, position: "absolute", left: 0, right: 0, top: height * 0.43 }}>
                {chip("重新开始", () => a.reset(false), true)}
                {chip("空白开局", () => a.reset(true))}
              </View>
            )}
          </View>
        );
      }}
    </View>
  );
}
