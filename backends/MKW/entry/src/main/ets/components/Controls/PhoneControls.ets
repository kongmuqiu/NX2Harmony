import { ControlButton } from './ControlButton';
import { TouchStick } from './TouchStick';
import { SwipeLook } from './SwipeLook';
import { KeySpec } from './KeySpec';
import { ACTION_KEYS, GameProfile } from '../../common/GameProfile';
import { STANDARD_KEYS } from './StandardKeys';

// The on-screen controller: the game's keys (common/GameProfile.ets ACTION_KEYS: standard nn::hid button bits, so
// independent of the game version), the left stick, and the right stick as a swipe area (only for a game that wants
// one, GameProfile.swipeLook) or a second stick (dualStick). Actions with no verified game-state hook stay dimmed. The
// menu button and the right-stick switch are in the game menu.
@Component
export struct PhoneControls {
  @Prop areaWidth: number = 0;
  @Prop areaHeight: number = 0;
  @Prop screenCenterX: number = 0;
  @Prop overlayClearance: number = 0;
  @Prop controlEnabled: boolean = true;
  @Prop resetVersion: number = 0;
  @Prop dualStick: boolean = false;
  @Prop standard: boolean = false;   // the Switch's own layout (StandardKeys.ets) instead of the game's

  @Prop fadeWhenIdle: boolean = false;
  @State idle: boolean = false;
  private fadeTimer: number = -1;
  private fadeEpoch: number = 0;
  private fingers: Set<number> = new Set<number>();

  private cancelFade(): void {
    this.fadeEpoch++;
    if (this.fadeTimer !== -1) {
      clearTimeout(this.fadeTimer);
      this.fadeTimer = -1;
    }
  }

  private armFade(): void {
    if (!this.fadeWhenIdle || this.fingers.size > 0) return;
    this.cancelFade();
    const epoch = this.fadeEpoch;
    this.fadeTimer = setTimeout(() => {
      if (this.fadeEpoch !== epoch) return;
      this.fadeTimer = -1;
      if (this.fingers.size === 0 && this.fadeWhenIdle) this.idle = true;
    }, 3000);
  }

  aboutToAppear(): void {
    this.fingers.clear();
    this.idle = false;
    this.armFade();
  }

  aboutToDisappear(): void {
    this.cancelFade();
    this.fingers.clear();
  }

  private noteTouch(e: TouchEvent): void {
    if (!this.fadeWhenIdle || e.type === TouchType.Move) return;
    this.cancelFade();
    this.idle = false;
    if (e.type === TouchType.Cancel) {
      this.fingers.clear();
    } else {
      for (let i = 0; i < e.changedTouches.length; ++i) {
        const id = e.changedTouches[i].id;
        if (e.type === TouchType.Down) this.fingers.add(id);
        else if (e.type === TouchType.Up) this.fingers.delete(id);
      }
    }
    this.armFade();
  }

  private keySize(): number { return Math.max(42, Math.min(54, this.areaHeight * 0.137)); }
  private stickSize(): number { return Math.max(100, Math.min(128, this.areaHeight * 0.33)); }
  // Direct SGSR output puts the performance panel at the edge of the fitted
  // picture. Keep Pause to the right of the 112 vp shortcut on either rotation.
  private pillWidth(k: KeySpec): number {
    return k.mask === 1024 ? Math.max(46, this.keySize() * 0.88) : this.keySize() * k.pill;
  }
  private pillX(k: KeySpec): number {
    const width = this.pillWidth(k);
    if (k.mask !== 1024 || this.screenCenterX <= 0 || this.areaWidth <= 0) return this.x(k.x, width);
    return this.x((this.screenCenterX + 61 + width / 2) / this.areaWidth, width);
  }
  private pillY(k: KeySpec): number {
    const compact = k.mask === 1024 && this.overlayClearance < 65 + this.pillWidth(k);
    return this.y(compact ? 0.28 : k.y, this.keySize() * k.factor);
  }

  private x(fraction: number, width: number): number {
    return Math.max(width * 0.08 + 4, Math.min(this.areaWidth - width * 1.08 - 4,
      this.areaWidth * fraction - width / 2));
  }
  private y(fraction: number, height: number): number {
    return Math.max(height * 0.08 + 4, Math.min(this.areaHeight - height * 1.08 - 4,
      this.areaHeight * fraction - height / 2));
  }

  @Builder
  private keyButton(k: KeySpec) {
    if (k.pill > 0) {
      ControlButton({ label: k.label, glyph: k.icon, tint: k.tint, padMask: k.mask, buttonSize: this.keySize() * k.factor,
        buttonWidth: this.pillWidth(k), controlEnabled: this.controlEnabled && k.available, resetVersion: this.resetVersion })
        .position({ x: this.pillX(k), y: this.pillY(k) })
    } else {
      ControlButton({ label: k.label, glyph: k.icon, tint: k.tint, padMask: k.mask, buttonSize: this.keySize() * k.factor,
        controlEnabled: this.controlEnabled && k.available, resetVersion: this.resetVersion })
        .position({ x: this.x(k.x, this.keySize() * k.factor), y: this.y(k.y, this.keySize() * k.factor) })
    }
  }

  build() {
    Stack({ alignContent: Alignment.TopStart }) {
      if (!this.dualStick && GameProfile.swipeLook) {
        SwipeLook({ areaWidth: this.areaWidth * 0.65, areaHeight: this.areaHeight,
          controlEnabled: this.controlEnabled, resetVersion: this.resetVersion })
          .position({ x: this.areaWidth * 0.35, y: 0 })
      }
      TouchStick({ side: 0, diameter: this.stickSize(), controlEnabled: this.controlEnabled, resetVersion: this.resetVersion })
        .position({ x: this.x(0.15, this.stickSize()), y: this.y(this.standard ? 0.79 : 0.70, this.stickSize()) })
      if (this.dualStick) {
        TouchStick({ side: 1, diameter: this.stickSize(), controlEnabled: this.controlEnabled, resetVersion: this.resetVersion })
          .position({ x: this.x(0.58, this.stickSize()), y: this.y(0.79, this.stickSize()) })
      }
      ForEach(this.standard ? STANDARD_KEYS : ACTION_KEYS, (k: KeySpec) => { this.keyButton(k) },
        (k: KeySpec) => (this.standard ? 's' : 'g') + k.label + k.mask)
    }
    .width(this.areaWidth).height(this.areaHeight)
    .opacity(this.fadeWhenIdle && this.idle ? 0.22 : 1)
    .onTouch((e: TouchEvent) => { this.noteTouch(e); })
    .hitTestBehavior(HitTestMode.Transparent)
  }
}
