// What differs between the games this shell runs: names, colours, where the game data lies, the on-screen keys and
// which settings the game uses. The rest of ets/ is meant to be the same in every game's project, but this copy is ahead
// of the other shells (OoT, Z-A, Tears of the Kingdom): SettingsModel, SettingsPanel, PhoneControls, TouchStick,
// GameMenu, SaveStore and SavesPanel read HIDDEN_SETTINGS, SETTING_OVERRIDES, GAME_PRESETS, stickLabels, swipeLook,
// layoutName and customStickY from here, pages/Game.ets reads sceneFps and sceneKeyThread, and the settings types live in
// components/Settings/SettingTypes.ets. A project taking those files needs these in its own GameProfile; its old
// behaviour is kept by HIDDEN_SETTINGS = [], SETTING_OVERRIDES = [], GAME_PRESETS = [], stickLabels = ['移动', '视角'],
// swipeLook = true, layoutName = '游戏定制', customStickY = 0.66, sceneFps = 30 and
// sceneKeyThread = 'render|totk-walk|logic|totk-walk' (docs/review/shell-mkw-survey.md 13).
// Samurai Warriors 5 1.03 (v196608, Switch 1 NVN1): the values below are docs/DESIGN-SW5.md S3, S13, S17, S20 and
// section 9 (the shell's table); Kirby Star Allies' shell is the base (this tree is KSA 264a840's).
import { KeySpec } from '../components/Controls/KeySpec';
import { Choice, SettingOption, Preset } from '../components/Settings/SettingTypes';

export class GameProfile {
  static readonly title: string = '战国无双5';                          // section 9: the shell in Simplified Chinese (the game itself is in Traditional)
  static readonly short: string = '战国无双';
  static readonly version: string = '1.03';                             // v196608, the NACP display version (prepared/sw5/control.json)
  static readonly accent: string = '#E5483B';                           // vermilion
  static readonly accent2: string = '#E6BE6E';                          // gold leaf
  static readonly dataDir: string = 'game-sw5';                          // files/<dataDir>/romfs.bin (S3; totk_napi.c GAME_DATA_DIR)
  static readonly seed: string = 'android/shaders/sw5196608/seed.vkpack';   // the Vulkan shader seed under files/ (S3; GAME_DIR)
  // 9,910,440,476 bytes (prepared/sw5/romfs/index.json: 141 files, 9.23 GiB); the time is TOTK's ~95 MB/s (17 GB in
  // ~3 min) scaled (section 9: about 2 minutes), not measured on this game's first start.
  static readonly firstBoot: string = '第一次启动会校验约 10 GB 游戏数据，大约 2 分钟；之后启动会快很多。';
  // Saves (components/Saves): each slot's progress file under the save root, as a pattern whose one group is the
  // slot number (no group: the game keeps one save at the root; '': not known yet, the save root counts as one save
  // when it has files); other files that mark a save root in an imported archive; an example for messages ('': not
  // known yet); the folder an export is zipped under (an import also finds the save root by it).
  // Samurai Warriors 5: not known yet (section 9: left empty until the first save on the phone shows its file names).
  static readonly saveSlot: string = '';
  static readonly saveMarkers: string[] = [];
  static readonly saveExample: string = '';
  static readonly saveZip: string = 'SW5 saves';
  // The on-screen controls (components/Controls): the sticks' captions (left, right), whether the free screen right of
  // the keys is a swipe camera (the right stick by distance), the name of the game's own key layout (设置 触屏按键布局,
  // the game menu). Samurai Warriors 5 turns its camera with the right stick (nxnative's KTGL profiles all use
  // pad_layout full, "the camera is on the right stick": dm/games/01002B00111A2000/game.tsv:14-15,
  // dm/games/0100AE00096EA000/README.md:14; docs/review/p0-platform.md:348-351), so the right side is a swipe camera.
  static readonly stickLabels: string[] = ['移动', '视角'];
  static readonly swipeLook: boolean = true;
  static readonly layoutName: string = '无双';
  // The left stick's centre height (a fraction of the game area) in the game's own layout (ACTION_KEYS); the standard
  // pad's is 0.79 (PhoneControls.ets, its D-pad above the stick). Kirby keeps 0.66, above its bottom-left HUD, with no
  // D-pad in its layout. Samurai Warriors 5's layout is the standard pad's keys at their places (ACTION_KEYS below), so
  // its stick is at the standard pad's 0.79 too: at 0.66 the stick's disc lies under 十字键 下 (0.13, 0.54) and the key,
  // drawn later, would take the upper part of the stick's touches (shell_check_sw5.py S26 checks every key and stick).
  static readonly customStickY: number = 0.79;
  // The scene the page reports to the system's game service (pages/Game.ets reportGameScene) beside the runtime's own
  // report (native-harmonyos/ohos/totk_napi.c gameperf_thread, ohos/ohos_gameperf.c); the system keeps whichever lands
  // last (oot-a103), so the two must agree. 60: the fixed present clock, as Kirby (docs/DESIGN-SW5.md S17, S26: the game
  // runs its N = 2 scenes at 30 on that clock; a 60 against 30 A/B is P7's). The key threads are the runtime's starting
  // pair; ohos_gameperf.c names the walker threads later (section 9, 关键线程).
  static readonly sceneFps: number = 60;
  static readonly sceneKeyThread: string = 'render|totk-walk|logic|totk-walk';
}

// The on-screen keys: Switch button bits (nn::hid), centre as fractions of the game area, size factor, ring colour,
// pill width (PhoneControls.ets; KeySpec.ets). The runtime ORs the bits of every finger held (frontend_ohos.c
// touch_merge_locked), so one key may hold two buttons.
// Samurai Warriors 5's default is the standard pad (touch_layout 'standard' below, components/Controls/StandardKeys.ets:
// every Switch button where it sits on the console; section 9 "首版标准手柄"): nxnative's KTGL profiles give the game
// the full pad layout and nothing more. This layout (无双) is the same keys at the same places (and the left stick at
// the same place, GameProfile.customStickY), with the four face
// buttons named by the series' usual default (Y 普通攻击, X 蓄力攻击, A 无双, B 跳跃: docs/review/p0-platform.md:352,
// 推断, not checked on this game). Each name keeps its button's letter, so a wrong name still says which button it is.
// The game's own controls page is read on the phone (P6, docs/DESIGN-SW5.md 10 P6) before these names are taken as
// fact or the layout is changed; R, ZR, ZL, L stay unnamed until then (section 11 #31).
export const ACTION_KEYS: KeySpec[] = [
  new KeySpec('ZL', '', 256, 0.055, 0.12, 1, '#8A94A6'),
  new KeySpec('L', '', 64, 0.14, 0.12, 1, '#8A94A6'),
  new KeySpec('上', 'dpad_up', 8192, 0.13, 0.30, 0.9),
  new KeySpec('左', 'dpad_left', 4096, 0.06, 0.42, 0.9),
  new KeySpec('右', 'dpad_right', 16384, 0.20, 0.42, 0.9),
  new KeySpec('下', 'dpad_down', 32768, 0.13, 0.54, 0.9),
  new KeySpec('L3', '', 16, 0.29, 0.92, 0.8),
  new KeySpec('R3', '', 32, 0.70, 0.92, 0.8),
  new KeySpec('ZR', '', 512, 0.86, 0.25, 1, '#8A94A6'),
  new KeySpec('R', '', 128, 0.945, 0.25, 1, '#8A94A6'),
  new KeySpec('蓄力 X', '', 4, 0.86, 0.407, 1, '#5B8CFF'),
  new KeySpec('普攻 Y', '', 8, 0.775, 0.52, 1, '#35D07F'),
  new KeySpec('无双 A', '', 1, 0.945, 0.52, 1, '#FF5D6C'),
  new KeySpec('跳跃 B', '', 2, 0.86, 0.68, 1, '#FFC53D'),
  new KeySpec('−', '', 2048, 0.39, 0.085, 0.75, '', 1.12),
  new KeySpec('+', '', 1024, 0.61, 0.085, 0.75, '', 1.12),
];

// Settings (components/Settings/SettingsModel.ets) this game has no use for: not shown, not compared by the presets
// and left out of env.txt, so the runtime's defaults hold (native-harmonyos/ohos/totk_napi.c). For Samurai Warriors 5
// (section 9, S20): 渲染分辨率 and 画面比例 have no patch (no dynamic resolution, no wide camera found offline, P1a O5;
// totk_napi.c drops TOTK_RENDER_RES and TOTK_ASPECT for SW5 anyway); 大贴图减半 stays at the runtime's 0 (S18: a lever
// after the texture census, O6); 主机模式 stays handheld (section 9: docked is not opened); 鸿蒙超级插帧 has no reader; the
// four 1.4.3 renderer reductions are read by Tears of the Kingdom's patches only. 划屏视角速度 stays (the swipe camera).
export const HIDDEN_SETTINGS: string[] = ['render_res', 'aspect', 'bc_half', 'console_mode', 'frame_gen',
  'far_clamp', 'shadow_cascades', 'point_shadows', 'shadows'];

// This game's own version of a shell option (same key and group: its title, default, choices and note).
// 游戏帧率 (fps_cap): the game paces itself, asking for present interval 1 and waiting out 1/fps in its own frame task,
// fps = 60 / N with N 1 or 2 by scene (P1a O4; docs/DESIGN-SW5.md S17, 8.2); the runtime fixes the cap, the guest vsync
// and the present clock at 60 (totk_napi.c), so there is nothing to choose; a 30 cap would play the N = 1 scenes at half
// speed. 超分辨率: default SGSR, no 鸿蒙空域超分 (XEngine): on the sRGB window it encodes the already display-encoded
// picture again (a washed-out picture on Kirby, ksa-v3c / ksa-v3d, 2026-11-30; section 9, PB:370); a stored 'xeg' falls
// back to the default. 超分辨率 / 输出分辨率: with an upscaler the picture always goes out at the window's own size and
// TOTK_APP_WIDTH is not read (vk_present_policy.h vk_present_output_size), so 输出分辨率 counts only with 超分辨率 关.
// 抗锯齿: TOTK_FXAA has no reader here, so 关 was the same as the game's own; SMAA runs on the game's output frame, UI
// included, before the upscaler (overlay vk_post.c, its fix open to SW5: S20). BC 贴图转 ETC2: its 关 (RGBA8, 4-8 times
// the memory) is not offered (section 9, S20; the transcode's cost is O6 / Q4's). 体感 and 震动: Kirby's shell defaults
// (震动 mid, 体感 on, both written to env.txt; C8); whether the game reads the six-axis sensor at all is not checked.
// 游戏语言: the game has Japanese and Traditional Chinese only (NACP 0x2004; S13): no 跟随系统 and no other language,
// 繁體中文 by default, written as TOTK_LANG (services.c desired_language answers ja as ja and anything else zh-Hant).
export const SETTING_OVERRIDES: SettingOption[] = [
  new SettingOption('fps_cap', '性能', '游戏帧率', '60', [new Choice('60', '游戏控制')],
    '游戏自行控制帧率，战斗目标约 30 帧。屏幕刷新率和实际战斗帧率可能不同。'),
  new SettingOption('bc_etc', '渲染', 'BC 贴图转 ETC2', 'fast',
    [new Choice('fast', '快'), new Choice('quality', '高质量')],
    '鸿蒙 GPU 没有 BC 格式：上传时把 BC 颜色贴图实时转成 ETC2（显存和采样带宽保持在压缩量级）；高质量转码更慢，换场景时可能多卡一下'),
  new SettingOption('upscaler', '画质', '超分辨率', 'sgsr',
    [new Choice('off', '关'), new Choice('fsr', 'FSR'), new Choice('sgsr', 'SGSR')],
    '把游戏输出的整帧画面（含界面）放大到屏幕原生分辨率，这时“输出分辨率”不起作用；关：按“输出分辨率”上屏，系统再拉伸到全屏。SGSR 比 FSR 省 GPU'),
  new SettingOption('aa', '画质', '抗锯齿', 'fxaa',
    [new Choice('fxaa', '游戏自带'), new Choice('smaa', '叠加 SMAA')],
    '游戏自带：不加处理；叠加 SMAA：在游戏输出的整帧画面（含界面）上、超分之前再做一遍 SMAA，边缘更干净，多一点 GPU 开销'),
  new SettingOption('output_res', '画面', '输出分辨率', 'native',
    [new Choice('1280', '1280'), new Choice('1920', '1920'), new Choice('native', '屏幕原生')],
    '只在“超分辨率”为“关”时生效：上屏图像的宽度，系统再拉伸到全屏；开超分时总是放大到屏幕原生分辨率'),
  new SettingOption('touch_layout', '操作', '触屏按键布局', 'standard',
    [new Choice('standard', '标准手柄'), new Choice('custom', GameProfile.layoutName)],
    '标准手柄：Switch 原样的 A B X Y、十字键、肩键和 + −；无双：同样的位置，四个主键标上普攻、蓄力、无双、跳跃（按同系列推断，还没对照游戏的操作说明核对）。游戏菜单里也能切换'),
  new SettingOption('gyro', '操作', '体感（陀螺仪）', 'on',
    [new Choice('on', '开'), new Choice('flip', '开（方向反了选这个）'), new Choice('off', '关')],
    '游戏会读手柄的六轴传感器时，这里用手机的陀螺仪代替；本作用不用体感还没核实。只在游戏画面在前台时打开传感器'),
  new SettingOption('game_language', '操作', '游戏语言', 'zh-Hant',
    [new Choice('zh-Hant', '繁體中文'), new Choice('ja', '日本語')],
    '本作只有繁体中文和日文'),
];

// The preset cards: only options this game uses, each preset with its own keys: 输出分辨率 only in 流畅, the one preset
// without an upscaler (the only case it counts). 均衡 is the defaults, so a first start shows it lit. Kirby's three cards
// (section 9: "照卡比三张，数字上机后重填"); nothing measured on this game yet, so the captions carry no numbers.
export const GAME_PRESETS: Preset[] = [
  new Preset('流畅', '不超分 · 输出 1920 · 游戏自带抗锯齿', ['upscaler', 'output_res', 'aa', 'bc_etc'],
    ['off', '1920', 'fxaa', 'fast']),
  new Preset('均衡', 'SGSR 超分 · 游戏自带抗锯齿', ['upscaler', 'aa', 'bc_etc'], ['sgsr', 'fxaa', 'fast']),
  new Preset('画质', 'FSR 超分 · 叠加 SMAA · 高质量 ETC2', ['upscaler', 'aa', 'bc_etc'], ['fsr', 'smaa', 'quality']),
];

// Shown while the game loads, one at a time.
export const TIPS: string[] = [
  '游戏中点屏幕顶部中间的小标签（或用返回手势）打开游戏菜单：返回游戏、设置、触屏按键、按键布局',
  '打开游戏菜单不会暂停游戏：要暂停，先用游戏自己的暂停（一般是 + 键），再打开菜单',
  '屏幕右侧空白处滑动可以转视角；游戏菜单里可以换成第二个摇杆',
  '现在只支持单人离线游玩：联网和本地多人都不能用',
  '连接手柄后触屏按键会自动隐藏；在游戏菜单里可以强制显示',
  '每次开始游戏前都会自动备份存档，在“存档”页可以恢复',
  '“设置”里的预设可以一键切换流畅、均衡、画质',
  '游戏语言在“设置”里选：繁體中文或日本語',
];
