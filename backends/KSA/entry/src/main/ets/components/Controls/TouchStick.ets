import totk from 'libtotk_ohos.so';   // the native runtime (native-harmonyos/ohos/frontend_ohos.c)
import { readTouchTimestamp } from './EventClock';
import { GameProfile } from '../../common/GameProfile';

// The stick's caption for side 0 (left) / 1 (right): the game's (GameProfile.stickLabels).
function stickLabel(side: number): string {
  const labels: string[] = GameProfile.stickLabels;
  return side < labels.length ? labels[side] : (side === 0 ? '移动' : '视角');
}

@Component
export struct TouchStick {
  @Prop side: number = 0;
  @Prop diameter: number = 116;
  @Prop @Watch('resetControl') controlEnabled: boolean = true;
  @Prop @Watch('resetControl') resetVersion: number = 0;
  @State private offsetX: number = 0;
  @State private offsetY: number = 0;
  @State private pressed: boolean = false;
  private pointer: number = -1;
  private epoch: number = 0;
  private downTimestamp: number = 0;
  private lastTimestamp: number = 0;

  private resetControl(): void {
    if (this.pointer >= 0) totk.cancelTouchPointer(this.pointer, this.epoch);
    this.pointer = -1;
    this.offsetX = 0;
    this.offsetY = 0;
    this.pressed = false;
  }

  aboutToDisappear(): void { this.resetControl(); }

  private move(touch: TouchObject): void {
    const radius = this.diameter * 0.34;
    let x = (touch.x - this.diameter / 2) / radius;
    let y = (this.diameter / 2 - touch.y) / radius;
    const length = Math.sqrt(x * x + y * y);
    if (length > 1) { x /= length; y /= length; }
    if (!totk.setTouchStick(this.pointer, this.side, x, y, this.epoch)) {
      this.resetControl();
      return;
    }
    this.offsetX = x * radius;
    this.offsetY = -y * radius;
    this.pressed = true;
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
      if (event.type === TouchType.Down && this.controlEnabled && this.pointer < 0) {
        if (touch.id < 0 || !Number.isFinite(touch.x) || !Number.isFinite(touch.y)) return;
        this.epoch = totk.getTouchInputEpoch();
        if (this.epoch === 0) return;
        this.pointer = touch.id;
        this.downTimestamp = timestamp;
        this.lastTimestamp = timestamp;
        this.move(touch);
      } else if (touch.id === this.pointer && timestamp >= this.lastTimestamp && event.type === TouchType.Move) {
        if (!Number.isFinite(touch.x) || !Number.isFinite(touch.y)) return;
        this.lastTimestamp = timestamp;
        this.move(touch);
      } else if (touch.id === this.pointer && timestamp >= this.downTimestamp && event.type === TouchType.Up) {
        this.resetControl();
      }
    });
  }

  build() {
    Stack({ alignContent: Alignment.Center }) {
      Circle().width(this.diameter).height(this.diameter)
        .fill('#2637434C').stroke(this.pressed ? '#85B7C9' : '#5C83929F').strokeWidth(1)
        .hitTestBehavior(HitTestMode.None)
      Circle().width(this.diameter * 0.67).height(this.diameter * 0.67)
        .fill(Color.Transparent).stroke('#415D6B78').strokeWidth(1)
        .hitTestBehavior(HitTestMode.None)
      Text(stickLabel(this.side))
        .fontSize(11).fontColor('#8DB1BDC7')
        .translate({ y: this.diameter * 0.34 })
        .hitTestBehavior(HitTestMode.None)
      Circle().width(this.diameter * 0.39).height(this.diameter * 0.39)
        .fill(this.pressed ? '#A654A3BD' : '#806E8798')
        .stroke(this.pressed ? '#C8F2FD' : '#8599AEBB').strokeWidth(1)
        .translate({ x: this.offsetX, y: this.offsetY })
        .hitTestBehavior(HitTestMode.None)
    }
    .width(this.diameter).height(this.diameter)
    .opacity(this.controlEnabled ? 1 : 0.4)
    .hitTestBehavior(HitTestMode.Block)
    .onTouch((event: TouchEvent) => { this.touch(event); })
    .accessibilityText(stickLabel(this.side).endsWith('摇杆') ? stickLabel(this.side) : stickLabel(this.side) + '摇杆')
    .accessibilityDescription('固定中心，松开回中')
  }
}
