// os.app.CanyonGuard — Window shell hosting `os.widget.CanyonGuardViewport`.

import { mount } from "nsh";
import { Window } from "nsh/desktop";
import { CanyonGuardViewportWidget } from "./canyon-guard-viewport-widget/CanyonGuardViewportWidget";

mount(() => (
  <Window id="main" transparent defaultSize={{ width: 1080, height: 680 }}>
    <CanyonGuardViewportWidget />
  </Window>
));
