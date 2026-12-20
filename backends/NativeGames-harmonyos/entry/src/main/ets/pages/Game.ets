// The Android port's native stack (native-harmonyos/, libtotk_ohos.so) in a full-screen XComponent: the runtime starts
// when the page appears, and the surface goes to its Vulkan presenter (native-harmonyos/ohos/frontend_ohos.c) as soon as
// its size is known. Until the game shows its first picture the loading screen covers it (bootStatus()). The on-screen
// controls (components/Controls) and any physical controller (the runtime reads them through GameControllerKit) feed
// the game's controller; the game menu (the small tab at the top centre, or the back gesture) continues, opens the
// settings, sets the on-screen keys (auto: hidden while a controller is connected) and the camera control, or goes
// back to the start page. The game's keyboard requests open a text dialog here.
// Launch from a PC: aa start ... --ps view game. Log: files/android/totk-native.log.
import totk from 'libtotk_ohos.so';
import { TextRequest, GamepadStatus, BootStatus } from 'libtotk_ohos.so';
import { common, Want } from '@kit.AbilityKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { PhoneControls } from '../components/Controls/PhoneControls';
import { TotkSettings } from '../components/Settings/SettingsModel';
import { SaveStore } from '../components/Saves/SaveStore';
import { SettingsPanel } from '../components/Settings/SettingsPanel';
import { LoadingOverlay, BootTracker, FRAMES_TO_SHOW } from '../components/Loading/LoadingOverlay';
import { GameMenu } from '../components/Menu/GameMenu';
import { screenLongSide, screenShortSide, runtimeGameVersion } from '../common/Device';
import { icon } from '../common/Icons';
import { Ui, alpha } from '../common/Theme';
import { GameProfile } from '../common/GameProfile';
import { GameButton } from '../common/Widgets';

const KEYCODE_BUTTON_SELECT: number = 2311;   // a controller's Select / View: the Switch's Minus
const SWITCH_MINUS_BIT: number = 11;

class TotkSurface extends XComponentController {
  private attached: boolean = false;

  onSurfaceCreated(surfaceId: string): void {
    hilog.info(0x4D47, 'NGGame', 'surface created %{public}s', surfaceId);
  }

  onSurfaceChanged(surfaceId: string, rect: SurfaceRect): void {
    const w = Math.round(rect.surfaceWidth);
    const h = Math.round(rect.surfaceHeight);
    if (!this.attached) {
      this.attached = totk.setSurface(surfaceId, w, h) === 0;
      hilog.info(0x4D47, 'NGGame', 'surface %{public}s %{public}dx%{public}d attached=%{public}s', surfaceId, w, h,
        String(this.attached));
    } else {
      totk.surfaceChanged(w, h);
    }
  }

  onSurfaceDestroyed(surfaceId: string): void {
    this.attached = false;
    totk.surfaceDestroyed();
  }
}

@Entry
@Component
struct Game {
  private surface: TotkSurface = new TotkSurface();
  private poll: number = -1;
  private bootPoll: number = -1;
  private pageAlive: boolean = false;
  private pageGeneration: number = 0;
  private selectHeld: boolean = false;
  @State startFailure: string = '';
  @State controlsForeground: boolean = true;
  @State resetVersion: number = 0;
  private pollEpoch: number = 0;  // reject callbacks queued before a hide
  private controllers: number = 0;
  private tracker: BootTracker = new BootTracker();
  @State areaWidth: number = 0;
  @State areaHeight: number = 0;
  @State dualStick: boolean = false;
  @State standardPad: boolean = false;   // the Switch's own on-screen layout (setting touch_layout)
  @State showSettings: boolean = false;
  @State menuOpen: boolean = false;
  @State touchMode: string = 'auto';   // auto: hidden while a controller is connected; show; hide
  @State settings: TotkSettings = new TotkSettings();
  // Only the panel edits this draft. A layout change must never save cancelled edits.
  @State settingsDraft: TotkSettings = new TotkSettings();
  @State touchShown: boolean = true;
  @State textAsk: TextRequest | undefined = undefined;
  @State textValue: string = '';
  @State loading: boolean = true;
  @State bootStep: number = 0;
  @State bootOverall: number = 0;
  @State bootAmount: string = '';
  @State bootElapsed: number = 0;

  private context(): common.UIAbilityContext {
    return this.getUIContext().getHostContext() as common.UIAbilityContext;
  }

  // Settings apply at the next start: save them (env.txt) and restart the app straight back into this page.
  private applySettings(): void {
    let saved = false;
    const context = this.context();
    try {
      this.settingsDraft.save(context.filesDir, screenLongSide(), screenShortSide());
      saved = true;
      const want: Want = { bundleName: context.abilityInfo.bundleName, abilityName: context.abilityInfo.name,
        parameters: { 'view': 'game' } };
      context.getApplicationContext().restartApp(want);
    } catch (e) {
      hilog.error(0x4D47, 'NGGame', 'apply settings: %{public}s', String(e));
      try {
        this.getUIContext().getPromptAction().showToast({ message: saved ?
          '设置已保存，但未能重启。请手动重新打开应用。' : '设置保存失败，请检查可用空间后重试。' });
      } catch (toastError) {
        // Keep the draft visible even if the notification service is unavailable.
      }
    }
  }

  private goHome(): void {
    this.getUIContext().showAlertDialog({
      title: '回到启动页？',
      message: '游戏会关闭，没存档的进度会丢失。',
      primaryButton: { value: '取消', action: () => {} },
      secondaryButton: { value: '回到启动页', action: () => {
        const context = this.context();
        try {
          const want: Want = { bundleName: context.abilityInfo.bundleName, abilityName: context.abilityInfo.name };
          context.getApplicationContext().restartApp(want);
        } catch (e) {
          hilog.error(0x4D47, 'NGGame', 'back to the launcher: %{public}s', String(e));
        }
      } }
    });
  }

  private updateTouch(): void {
    const shown = this.touchMode === 'show' ||
      (this.touchMode === 'auto' && (this.controllers === 0 || this.settings.get('touch_controls') === 'always'));
    if (shown !== this.touchShown) this.touchShown = shown;
  }

  // Once a second: the on-screen controls hide while a controller is connected (touchMode auto).
  private checkControllers(): void {
    const status: GamepadStatus = totk.gamepadStatus();
    const n = Math.max(0, status.count);
    if (n === this.controllers) return;
    try {
      if (n > 0 && this.controllers === 0) {
        this.getUIContext().getPromptAction().showToast({ message: '已连接手柄' + (status.name.length > 0 ? '：' + status.name : '') });
      } else if (n === 0 && this.controllers > 0) {
        this.getUIContext().getPromptAction().showToast({ message: '手柄已断开' });
      }
    } catch (e) {
      // A disappearing toast must not leave on-screen buttons hidden after a disconnect.
      hilog.warn(0x4D47, 'NGGame', 'controller notification unavailable');
    }
    this.controllers = n;
    this.updateTouch();
  }

  // Four times a second until the first picture: the loading screen's stage and progress.
  private checkBoot(): void {
    const s: BootStatus = totk.bootStatus();
    this.tracker.update(s);
    this.bootStep = this.tracker.step;
    this.bootOverall = this.tracker.overall;
    this.bootAmount = this.tracker.amount;
    this.bootElapsed = this.tracker.elapsed;
    if (s.frames >= FRAMES_TO_SHOW) {   // the game draws black frames for a moment before its own screens
      if (this.bootPoll >= 0) clearInterval(this.bootPoll);
      this.bootPoll = -1;
      this.getUIContext().animateTo({ duration: 450, curve: Curve.EaseOut }, () => { this.loading = false; });
    }
  }

  private startPolling(): void {
    if (!this.pageAlive || this.poll >= 0) return;
    const epoch = this.pollEpoch;
    this.poll = setInterval(() => {
      if (epoch === this.pollEpoch) this.checkControllers();
    }, 1000);
    if (this.loading) {
      this.bootPoll = setInterval(() => {
        if (epoch === this.pollEpoch && this.bootPoll >= 0) this.checkBoot();
      }, 250);
      this.checkBoot();
    }
  }

  private stopPolling(): void {
    this.pollEpoch++;
    if (this.poll >= 0) clearInterval(this.poll);
    if (this.bootPoll >= 0) clearInterval(this.bootPoll);
    this.poll = -1;
    this.bootPoll = -1;
  }

  aboutToAppear(): void {
    const context = this.context();
    try {
      new SaveStore(context.filesDir, context.cacheDir).prepare();
    } catch (e) {
      this.failStart('save recovery');
      return;
    }
    this.settings = TotkSettings.load(context.filesDir);
    if (this.settings.loadError) {
      this.failStart('settings recovery');
      return;
    }
    this.standardPad = this.settings.get('touch_layout') === 'standard';
    this.pageAlive = true;
    this.startFailure = '';
    const generation = ++this.pageGeneration;
    try {
      // The runtime can ask for input as soon as its thread starts.
      const registered = totk.onTextInput((req: TextRequest) => {
        if (!this.pageAlive || generation !== this.pageGeneration) {
          totk.textInputDone(req.serial, null);
          return;
        }
        this.textValue = req.initial;
        this.textAsk = req;
      });
      if (!registered) {
        this.failStart('input registration');
        return;
      }
      const result = totk.start(context.filesDir);
      hilog.info(0x4D47, 'NGGame', 'start: %{public}s', result);
      if (result !== 'started' && result !== 'already started') {
        this.failStart(result);
        return;
      }
    } catch (e) {
      this.failStart(String(e));
      return;
    }
    this.startPolling();
  }

  private failStart(reason: string): void {
    this.pageAlive = false;
    this.stopPolling();
    this.answerText(null);
    this.loading = false;
    this.startFailure = '游戏启动失败。请检查可用空间，返回启动页后重试。';
    if (reason === 'cannot create the runtime thread') {
      this.startFailure = '系统无法创建运行线程。请关闭其他应用后重试。';
    } else if (reason === 'save recovery') {
      this.startFailure = '存档尚未就绪。请返回启动页，等待存档操作结束并检查备份。';
    } else if (reason === 'settings recovery') {
      this.startFailure = '无法读取设置。请返回启动页重试或修复设置。';
    } else if (reason === 'input registration') {
      this.startFailure = '无法连接文字输入服务。请返回启动页后重试。';
    } else if (reason === 'start in progress') {
      this.startFailure = '启动任务正在进行，请勿重复启动。';
    }
    hilog.error(0x4D47, 'NGGame', 'native start failed: %{public}s', reason);
  }

  private returnAfterFailure(): void {
    try {
      const context = this.context();
      const want: Want = { bundleName: context.abilityInfo.bundleName, abilityName: context.abilityInfo.name };
      context.getApplicationContext().restartApp(want);
    } catch (e) {
      this.startFailure = '无法返回启动页。请关闭应用后重新打开。';
    }
  }

  private selectButton(down: boolean): void {
    if (down && (!this.pageAlive || !this.controlsForeground || this.menuOpen ||
      this.showSettings || this.textAsk !== undefined)) return;
    if (down === this.selectHeld) return;
    this.selectHeld = down;
    totk.setPadKey(SWITCH_MINUS_BIT, down);
  }

  aboutToDisappear(): void {
    this.selectButton(false);
    this.pageAlive = false;
    this.stopPolling();
    this.answerText(null);
  }

  onPageShow(): void {
    if (!this.pageAlive) return;
    this.controlsForeground = true;
    totk.setForeground(true);
    this.startPolling();
  }

  onPageHide(): void {
    this.controlsForeground = false;
    this.selectButton(false);
    this.resetVersion++;
    this.stopPolling();
    totk.setForeground(false);
  }

  // The back gesture opens and closes the game menu; it never leaves the game by itself.
  onBackPress(): boolean {
    if (this.startFailure) {
      this.returnAfterFailure();
    } else if (this.textAsk !== undefined) {
      this.answerText(null);
    } else if (this.showSettings) {
      this.showSettings = false;
    } else {
      this.menuOpen = !this.menuOpen;
    }
    return true;
  }

  private answerText(text: string | null): void {
    if (this.textAsk === undefined) return;
    const serial = this.textAsk.serial;
    this.textAsk = undefined;
    this.textValue = '';
    totk.textInputDone(serial, text);
  }

  private validText(req: TextRequest): boolean {
    const max = req.maxLength > 0 ? req.maxLength : 500;
    return this.textAsk?.serial === req.serial && this.textValue.length >= req.minLength &&
      this.textValue.length <= max && (!req.digitsOnly || /^[0-9]*$/.test(this.textValue));
  }

  @Builder
  private textDialog(req: TextRequest) {
    Column() {
      Text(req.prompt.length > 0 ? req.prompt : '输入文字').fontSize(17).fontWeight(FontWeight.Bolder).fontColor(Ui.text)
        .margin({ bottom: 12 })
      TextInput({ text: this.textValue, placeholder: req.maxLength > 0 ? '最多 ' + req.maxLength + ' 个字' : '' })
        .type(req.secure ? (req.digitsOnly ? InputType.NUMBER_PASSWORD : InputType.Password) :
          (req.digitsOnly ? InputType.Number : InputType.Normal))
        .maxLength(req.maxLength > 0 ? req.maxLength : 500)
        .defaultFocus(true)
        .backgroundColor(Ui.card2)
        .fontColor(Ui.text)
        .onChange((v: string) => { if (this.textAsk?.serial === req.serial) this.textValue = v; })
        .onSubmit(() => { if (this.validText(req)) this.answerText(this.textValue); })
      Row() {
        GameButton({ label: '取消', onTap: () => { if (this.textAsk?.serial === req.serial) this.answerText(null); } }).margin({ right: 12 })
        GameButton({ label: '确定', badgeName: 'check', primary: true, active: this.validText(req),
          onTap: () => { if (this.validText(req)) this.answerText(this.textValue); } })
      }.margin({ top: 14 })
    }
    .width('56%')
    .padding(18)
    .backgroundColor(alpha(Ui.bg2, 0.96))
    .borderRadius({ topLeft: 22, bottomRight: 22, topRight: 8, bottomLeft: 8 })
    .border({ width: 1.5, color: alpha(GameProfile.accent, 0.5) })
    .alignItems(HorizontalAlign.End)
  }

  build() {
    Stack() {
      XComponent({ type: XComponentType.SURFACE, controller: this.surface })
        .width('100%')
        .height('100%')
        .focusable(true)
        .defaultFocus(true)
      if (this.startFailure.length > 0) {
        Column({ space: 16 }) {
          Text(this.startFailure).fontSize(17).fontColor(Ui.text).textAlign(TextAlign.Center)
          GameButton({ label: '返回启动页', primary: true, onTap: () => { this.returnAfterFailure(); } })
        }.width('76%').padding(24).backgroundColor(Ui.bg2).borderRadius(16)
      } else if (this.loading) {
        LoadingOverlay({ step: this.bootStep, overall: this.bootOverall, amount: this.bootAmount, elapsed: this.bootElapsed })
          .transition(TransitionEffect.OPACITY)
      }
      if (this.startFailure.length === 0 && this.areaWidth > 0 && this.areaHeight > 0) {
        if (this.touchShown && !this.loading) {
          PhoneControls({ areaWidth: this.areaWidth, areaHeight: this.areaHeight, dualStick: this.dualStick,
            standard: this.standardPad, resetVersion: this.resetVersion,
            fadeWhenIdle: this.settings.get('touch_idle') === 'on',
            controlEnabled: this.controlsForeground && !this.menuOpen && !this.showSettings && this.textAsk === undefined })
            .position({ x: 0, y: 0 })
        }
        // the game menu's pull tab: small and faint at the top centre, out of the keys' way; its touch area is larger
        Stack() {
          Image(icon('dpad_down')).width(11).height(11).fillColor(Ui.text)
        }
        .width(64).height(15)
        .borderRadius({ bottomLeft: 10, bottomRight: 10 })
        .backgroundColor(alpha(Ui.bg2, 0.6))
        .border({ width: { left: 1, right: 1, bottom: 1.5 }, color: alpha(GameProfile.accent, 0.7) })
        .opacity(0.55)
        .position({ x: (this.areaWidth - 64) / 2, y: 0 })
        .responseRegion({ x: -14, y: 0, width: 92, height: 34 })
        .onClick(() => { this.menuOpen = true; })
        .accessibilityText('游戏菜单')
      }
      if (this.menuOpen) {
        GameMenu({ touchMode: this.touchMode, dualStick: this.dualStick, standard: this.standardPad,
          onResume: () => { this.menuOpen = false; },
          onSettings: () => {
            this.settingsDraft = TotkSettings.load(this.context().filesDir);
            this.menuOpen = false;
            this.showSettings = true;
          },
          onTouchMode: () => {
            this.touchMode = this.touchMode === 'auto' ? 'show' : this.touchMode === 'show' ? 'hide' : 'auto';
            this.updateTouch();
          },
          onToggleLook: () => { this.dualStick = !this.dualStick; },
          onLayout: () => {
            const next = !this.standardPad;
            const layout = next ? 'standard' : 'custom';
            try {
              const saved = TotkSettings.load(this.context().filesDir);
              saved.set('touch_layout', layout);
              saved.save(this.context().filesDir, screenLongSide(), screenShortSide());
              this.settings.set('touch_layout', layout);
              this.standardPad = next;
            } catch (e) {
              hilog.error(0x4D47, 'NGGame', 'save the layout: %{public}s', String(e));
              try {
                this.getUIContext().getPromptAction().showToast({ message: '未能保存按键布局，已保留原布局。' });
              } catch (toastError) {
                // No state change depends on toast availability.
              }
            }
          },
          onHome: () => { this.goHome(); } })
      }
      if (this.showSettings) {
        Stack() {
          Column().width('100%').height('100%').backgroundColor('#A6000000')
          Column() {
            SettingsPanel({ settings: $settingsDraft, gameVersion: runtimeGameVersion(), applyLabel: '应用并重启',
              onApply: () => { this.applySettings(); }, onClose: () => { this.showSettings = false; } })
          }
          .width('88%').height('92%')
          .padding(14)
          .backgroundColor(alpha(Ui.bg2, 0.97))
          .borderRadius({ topLeft: 24, bottomRight: 24, topRight: 8, bottomLeft: 8 })
          .border({ width: 1.5, color: alpha(GameProfile.accent, 0.5) })
        }.width('100%').height('100%')
      }
      if (this.textAsk !== undefined) {
        Stack() {
          Column().width('100%').height('100%').backgroundColor('#80000000').hitTestBehavior(HitTestMode.Block)
          this.textDialog(this.textAsk)
        }.width('100%').height('100%')
      }
    }
    .width('100%')
    .height('100%')
    .backgroundColor(Color.Black)
    .onKeyEvent((event: KeyEvent) => {
      if (event.keyCode === KEYCODE_BUTTON_SELECT && (event.type === KeyType.Down || event.type === KeyType.Up)) {
        this.selectButton(event.type === KeyType.Down);
        event.stopPropagation();
      }
    })
    .onAreaChange((_old: Area, area: Area) => {
      this.areaWidth = Number(area.width);
      this.areaHeight = Number(area.height);
    })
  }
}
