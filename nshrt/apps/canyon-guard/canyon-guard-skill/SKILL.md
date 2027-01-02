# Canyon Guard (`os.app.CanyonGuard`)

Procedural 3D MOBA floating-island tower defense powered by real `three.core.js` (Three.js r184 Core) running directly inside NSH and streaming scenes over a 2 MiB zero-copy binary SHM channel to `/bin/desk-sokol3d`.

## Capabilities
- Select any of 12 rune tower pads (`selectPad` 0..11)
- Build `ballista` (箭塔 90G), `prism` (法塔 130G), or `ember` (炮塔 150G) towers (`buildTower`)
- Upgrade towers Lv.1 -> Lv.3 (`upgradeTower`) and sell for 65% refund (`sellTower`)
- Tap a plot or tower directly. Select Meteor (陨石) or Frost (冰霜), then tap the target location on the island.
- Defend the Blue Nexus across 10 waves including the Wave-10 Tyrant Colossus (`nextWave`, `toggleSpeed`, `togglePause`, `reset`)
- Orbit, zoom, and switch camera presets around the floating canyon diorama (`orbit`, `zoom`, `setCamPreset`)
- Drag with the left mouse button or one finger to orbit and tilt. Twist two fingers to rotate; pinch or use the wheel to zoom. Dragging never consumes an armed spell.
- In 镜头, choose 边缘平滑 for normal play or 高清 4× for a slower, supersampled view. State reports `antialias`, `yaw`, `pitch` and `distance`; `camPreset: -1` means manual framing.

For the hosted viewport use `ewok app control os.app.CanyonGuard selectPad index=3`,
then `ewok app control os.app.CanyonGuard buildTower type=prism`.
The `fps` field counts newly presented scene snapshots, not repeated redraws.
