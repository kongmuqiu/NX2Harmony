import totk from 'libtotk_ohos.so';   // the native runtime (native-harmonyos/ohos/frontend_ohos.c)
import { readTouchTimestamp } from './EventClock';

// Relative drag uses the standard right-stick HID path (distance-following,
// frontend_ohos.c addTouchLook). It does not read or write version-specific
// camera objects; lifting, cancelling or changing modes releases the pointer.
@Component
export struct SwipeLook {
  @Prop @Watch('resetControl') areaWidth: number = 0;
  @Prop @Watch('resetControl') areaHeight: number = 0;
  @Prop @Watch('resetControl') controlEnabled: boolean = true;
  @Prop @Watch('resetControl') resetVersion: number = 0;
  private pointer: number = -1;
  private epoch: number = 0;
  private downTimestamp: number = 0;
  private lastTimestamp: number = 0;
  private lastX: number = 0;
  private lastY: number = 0;

  private resetControl(): void {
    // A cancelled drag (including a mode change) has no pending motion.
    if (this.pointer >= 0) totk.cancelTouchPointer(this.pointer, this.epoch);
    this.pointer = -1;
  }

  aboutToDisappear(): void { this.resetControl(); }

  private begin(touch: TouchObject, timestamp: number): void {
    this.epoch = totk.getTouchInputEpoch();
    if (this.epoch === 0 || touch.id < 0) return;
    this.pointer = touch.id;
    this.downTimestamp = timestamp;
    this.lastTimestamp = timestamp;
    this.lastX = touch.x;
    this.lastY = touch.y;
  }

  private move(touch: TouchObject, timestamp: number): void {
    if (timestamp < this.lastTimestamp || !Number.isFinite(touch.x) || !Number.isFinite(touch.y)) return;
    // The finger's distance, in fractions of the area's height (the same physical gesture on every phone). The runtime
    // (frontend_ohos.c addTouchLook) turns it into right-stick input as the game reads the pad, so the camera follows
    // the finger and stops in the frame after it stops; a stick velocity from here lagged and dropped short swipes.
    const h = Math.max(200, this.areaHeight);
    const dx = (touch.x - this.lastX) / h;
    const dy = (this.lastY - touch.y) / h;
    this.lastTimestamp = timestamp;
    this.lastX = touch.x;
    this.lastY = touch.y;
    if ((dx !== 0 || dy !== 0) && !totk.addTouchLook(this.pointer, dx, dy, this.epoch)) this.resetControl();
  }

  private touch(event: TouchEvent): void {
    const timestamp = readTouchTimestamp(event);
    if (!Number.isFinite(timestamp)) return;
    if (event.type === TouchType.Cancel) {
      if (timestamp >= this.downTimestamp && (event.changedTouches.length === 0 ||
        event.changedTouches.some((item: TouchObject) => item.id === this.pointer))) this.resetControl();
      return;
    }
    if (event.type === TouchType.Down && this.pointer >= 0 && this.epoch !== totk.getTouchInputEpoch()) {
      this.resetControl();
    }
    event.changedTouches.forEach((touch: TouchObject) => {
      if (event.type === TouchType.Down && this.controlEnabled && this.pointer < 0 &&
        Number.isFinite(touch.x) && Number.isFinite(touch.y)) {
        this.begin(touch, timestamp);
      } else if (touch.id === this.pointer && timestamp >= this.downTimestamp) {
        if (event.type === TouchType.Move) this.move(touch, timestamp);
        else if (event.type === TouchType.Up) {
          // A normal lift still delivers the final, already submitted distance.
          totk.releaseTouchPointer(this.pointer, this.epoch);
          this.pointer = -1;
        }
      }
    });
  }

  build() {
    Stack() {}
      .width(this.areaWidth).height(this.areaHeight)
      .backgroundColor(Color.Transparent)
      .hitTestBehavior(HitTestMode.Block)
      .onTouch((event: TouchEvent) => { this.touch(event); })
      .accessibilityText('划屏视角区域')
      .accessibilityDescription('在右侧空白区域拖动调整视角，停止拖动或松开后停止转动')
  }
}
