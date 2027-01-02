import type { GestureResponderEvent, WheelEvent } from "nsh";

type CameraActions = {
  orbit(yaw: number, pitch: number): void;
  zoom(delta: number): void;
  tap(u: number, v: number): void;
};

// NSH forwards the left mouse button through the same touch stream as a finger.
// Keep the whole stream here: a synthetic onPress after a drag must not cast a spell.
export function mapGestures(bounds: () => { w: number; h: number }, actions: CameraActions) {
  type Point = GestureResponderEvent["touches"][number];
  let previous: Point[] = [];
  let moved = false;

  function move(points: Point[]) {
    const [a, b] = previous;
    const [p, q] = points;
    if (!a || !p) return;
    if (a.identifier !== p.identifier || b?.identifier !== q?.identifier) {
      moved = true;
      previous = points;
      return;
    }
    const dx = p.locationX - a.locationX;
    const dy = p.locationY - a.locationY;
    if (!moved && dx * dx + dy * dy < 36) return;
    moved = true;
    previous = points;
    if (b && q) {
      const x = b.locationX - a.locationX,
        y = b.locationY - a.locationY;
      const u = q.locationX - p.locationX,
        v = q.locationY - p.locationY;
      const before = Math.hypot(x, y),
        after = Math.hypot(u, v);
      if (Math.min(before, after) < 12) return;
      actions.zoom(2.4 * Math.log(before / after));
      actions.orbit(Math.atan2(x * v - y * u, x * u + y * v), 0);
    } else if (dx || dy) {
      const { w, h } = bounds();
      actions.orbit((-dx * Math.PI) / Math.min(w, h), (dy * 1.8) / h);
    }
  }

  return {
    onTouchStart(e: GestureResponderEvent) {
      previous = e.touches;
      moved = previous.length > 1;
    },
    onTouchMove(e: GestureResponderEvent) {
      move(e.touches);
    },
    onTouchEnd(e: GestureResponderEvent) {
      if (e.touches.length) {
        previous = e.touches;
        moved = true;
        return;
      }
      // A fast flick may deliver its only displacement in the release event.
      if (previous.length === 1) {
        move([e]);
        const { w, h } = bounds();
        const u = e.locationX / w,
          v = e.locationY / h;
        if (!moved && u >= 0 && u <= 1 && v >= 0 && v <= 1) actions.tap(u, v);
      }
      previous = [];
    },
    onTouchCancel() {
      previous = [];
    },
    onWheel(e: WheelEvent) {
      if (e.delta.y) actions.zoom(Math.max(-0.5, Math.min(0.5, e.delta.y * 0.004)));
    },
  };
}
