// What differs between the games this shell runs: names, colours, where the game data lies, the on-screen keys and
// which settings the game uses. The rest of ets/ is meant to be the same in every game's project, but this copy is ahead
// of the other shells (OoT, Z-A, Tears of the Kingdom): SettingsModel, SettingsPanel, PhoneControls, TouchStick,
// GameMenu, SaveStore and SavesPanel read HIDDEN_SETTINGS, SETTING_OVERRIDES, GAME_PRESETS, stickLabels, swipeLook and
// layoutName from here, and the settings types live in components/Settings/SettingTypes.ets. A project taking those
// files needs these in its own GameProfile; its old behaviour is kept by HIDDEN_SETTINGS = [], SETTING_OVERRIDES = [],
// GAME_PRESETS = [], stickLabels = ['移动', '视角'], swipeLook = true and layoutName = '游戏定制'
// (docs/review/shell-mkw-survey.md 13).
import { KeySpec } from '../components/Controls/KeySpec';
import { Choice, SettingOption, Preset } from '../components/Settings/SettingTypes';

export class GameProfile {
  static readonly title: string = '马力欧赛车 世界';
  static readonly short: string = '马车世界';
  static readonly version: string = '1.8.0';                            // v917504 (assets/expected-mkw-v917504.json)
  static readonly accent: string = '#E4002B';
  static readonly accent2: string = '#FBD000';
  static readonly dataDir: string = 'game-mkw';                          // files/<dataDir>/romfs.bin
  static readonly seed: string = 'android/shaders/mkw917504/seed.vkpack';   // the Vulkan shader seed under files/
  // 23,485,398,457 bytes (the verification record): 21.9 GiB, as the launcher's chip shows it; the time is TOTK's
  // ~95 MB/s (17 GB in ~3 min) scaled, not measured on this game's first start.
  static readonly firstBoot: string = '第一次启动会校验约 22 GB 游戏数据，大约 4 分钟；之后启动会快很多。';
  // Saves (components/Saves): each slot's progress file under the save root, as a pattern whose one group is the
  // slot number (no group: the game keeps one save at the root; '': not known yet, the save root counts as one save
  // when it has files); other files that mark a save root in an imported archive; an example for messages ('': not
  // known yet); the folder an export is zipped under (an import also finds the save root by it).
  // TODO(P5): Mario Kart World's save files are not known yet (nxnative's notes do not name them): fill these in from
  // the first save made on the phone (files/android/user-data/save/<uid>), as Z-A's project did.
  static readonly saveSlot: string = '';
  static readonly saveMarkers: string[] = [];
  static readonly saveExample: string = '';
  static readonly saveZip: string = 'MKW saves';
  // The on-screen controls (components/Controls): the sticks' captions (left, right), whether the free screen right of
  // the keys is a swipe camera (the right stick by distance; a racing game wants no stray input there), the name of
  // the game's own key layout (设置 触屏按键布局, the game menu).
  static readonly stickLabels: string[] = ['转向', '右摇杆'];
  static readonly swipeLook: boolean = false;
  static readonly layoutName: string = '赛车';
}

// The on-screen keys: Switch button bits (nn::hid), centre as fractions of the game area, size factor, ring colour,
// pill width (PhoneControls.ets; KeySpec.ets). The runtime ORs the bits of every finger held (frontend_ohos.c
// touch_merge_locked), so one key may hold two buttons.
// Mario Kart World, held in both hands: the left thumb steers (the stick, PhoneControls: 0.15, 0.79) and has 道具 (L)
// above it, so L and R can be held at once; the right thumb rests on 加速 (A) with 漂移 up-left of it (A + R: one
// finger accelerates and hops / drifts, held for a charge jump), 刹车 (B) below R, 道具 (ZL) above A and 后视 (X)
// further up; R alone (menus, a standing charge) sits left of 漂移; 暂停 (+) at the top beside the game menu's tab.
// Menus: A confirms, B goes back, the stick moves. The other buttons (Y, −, D-pad, ZR, stick clicks): 按键布局 标准手柄.
// Placement: 加速 and 道具 ZL lean on the right side bar of the 16:9 picture (on a 2848x1320 panel the bars are ~0.088
// of the width each) and reach into the picture, 道具 L leans on the left one. The race rank on a 2848x1320 panel
// starts near x=0.78, y=0.845. Keep B to its left, below R and clear of the optional right stick even when pressed.
// TODO(P5): Check lap / item HUD placement on a race capture. Also try 道具
// ZL as A + ZL (257) and 后视 as A + X (5), so the right thumb need not leave 加速 for them, as 漂移 does (they would
// then also confirm in menus).
export const ACTION_KEYS: KeySpec[] = [
  new KeySpec('道具 L', 'throw', 64, 0.085, 0.50, 1.05, '#FF5D6C'),
  new KeySpec('加速 A', 'accel', 1, 0.92, 0.70, 1.35, '#35D07F'),
  new KeySpec('漂移', 'drift', 129, 0.81, 0.58, 1.3, '#5B8CFF'),
  new KeySpec('刹车 B', 'brake', 2, 0.722, 0.90, 1, '#FFC53D'),
  new KeySpec('道具 ZL', 'throw', 256, 0.925, 0.43, 1.05, '#FF5D6C'),
  new KeySpec('后视 X', 'eye', 4, 0.79, 0.33, 0.87, ''),
  new KeySpec('R', '', 128, 0.70, 0.74, 0.8, '#5B8CFF'),
  new KeySpec('暂停', 'pause', 1024, 0.61, 0.085, 0.75, '', 1.12),
];

// Settings (components/Settings/SettingsModel.ets) this game has no use for: not shown, not compared by the presets
// and left out of env.txt, so the runtime's defaults hold (native-harmonyos/ohos/totk_napi.c). For Mario Kart World
// (docs/review/shell-mkw-survey.md 2): 渲染分辨率 and 画面比例 are cleared by the runtime (wide screen is D9); 主机模式
// stays handheld until docked is measured against P4's memory gate; 鸿蒙超级插帧 has no reader; 大贴图减半 would
// change the sizes of the BC6H terrain P3 makes sparse; 划屏视角速度 drives the swipe camera this game does not have;
// the four 1.4.3 renderer reductions are read by Tears of the Kingdom's patches only.
export const HIDDEN_SETTINGS: string[] = ['render_res', 'console_mode', 'frame_gen', 'bc_half', 'look_speed', 'aspect',
  'far_clamp', 'shadow_cascades', 'point_shadows', 'shadows'];

// This game's own version of a shell option (same key and group: its title, default, choices and note).
// 游戏帧率 (fps_cap): the game runs its own 30 fps mode (overlay/runtime/game_patches_mkw.c, TOTK_OHOS_MKW_FPS, default
// 30): a fixed rate, not a cap; the runtime presents at 60 Hz whatever the cap (totk_napi.c), so the cap's 60 / 90 / 120
// changed nothing. The 60 fps mode is a comparison mode until P5 checks the game's speed; then it gets its own option
// for TOTK_OHOS_MKW_FPS. BC 贴图转 ETC2: no 关, whose RGBA8 decode takes 4-8 times the memory of those textures, while
// P4's memory gate is still open (docs/review/gpu-leak-kill-2026-11-20.md: the 6.14 GiB kill line, 3.6-5.0 GiB expected
// in a race). 超分辨率 / 输出分辨率: with an upscaler the picture always goes out at the window's own size and
// TOTK_APP_WIDTH is not read (the upstream android/gfx/vk_present_policy.h vk_present_output_size, called from the
// overlay's vk_draw.c), so 输出分辨率 counts only with 超分辨率 关. 抗锯齿: TOTK_FXAA has no reader here, so 关 was the same
// as the game's own; SMAA runs on the game's output frame, UI included, before the upscaler (overlay vk_post.c). 体感:
// the game imports the six-axis calls (docs/review/imports-v917504.tsv); with TOTK_GYRO=0 it gets no six-axis handle
// (overlay/runtime/hid_feedback.c), a path not run on this game yet, so 开 stays the default (the runtime's, and what
// the B5 run used). TODO(P5): whether the game steers by motion in handheld by default.
export const SETTING_OVERRIDES: SettingOption[] = [
  new SettingOption('fps_cap', '性能', '游戏帧率', '30', [new Choice('30', '30')],
    '固定 30 帧：游戏用自带的 30 帧模式（不是上限），画面按 60 Hz 输出；60 帧还在验证，暂不开放'),
  new SettingOption('bc_etc', '渲染', 'BC 贴图转 ETC2', 'fast',
    [new Choice('fast', '开（快）'), new Choice('quality', '开（高质量）')],
    '鸿蒙 GPU 没有 BC 格式：上传时把 BC 颜色贴图实时转成 ETC2，显存和采样带宽回到压缩量级。马车不提供“关”：解码成 RGBA8 要多用 4–8 倍显存，容易超过系统的显存线被结束'),
  new SettingOption('upscaler', '画质', '超分辨率', 'sgsr',
    [new Choice('off', '关'), new Choice('fsr', 'FSR'), new Choice('sgsr', 'SGSR'), new Choice('xeg', '鸿蒙空域超分')],
    '把游戏输出的整帧画面（含界面）放大到屏幕原生分辨率，这时“输出分辨率”不起作用；关：按“输出分辨率”上屏，系统再拉伸到全屏。鸿蒙空域超分是系统 XEngine 的 GPU 超分，不支持时改用 SGSR'),
  new SettingOption('aa', '画质', '抗锯齿', 'fxaa',
    [new Choice('fxaa', '游戏自带'), new Choice('smaa', '叠加 SMAA')],
    '游戏自带：不加处理；叠加 SMAA：在游戏输出的整帧画面（含界面）上、超分之前再做一遍 SMAA，边缘更干净，多一点 GPU 开销'),
  new SettingOption('output_res', '画面', '输出分辨率', 'native',
    [new Choice('1280', '1280'), new Choice('1920', '1920'), new Choice('native', '屏幕原生')],
    '只在“超分辨率”为“关”时生效：上屏图像的宽度，系统再拉伸到全屏；开超分时总是放大到屏幕原生分辨率'),
  new SettingOption('touch_layout', '操作', '触屏按键布局', 'custom',
    [new Choice('custom', GameProfile.layoutName), new Choice('standard', '标准手柄')],
    '赛车：加速、漂移、刹车、道具、后视按双手横握排好；标准手柄：Switch 原样的 A B X Y、十字键、肩键和 + −（游戏菜单里也能切换）'),
  new SettingOption('gyro', '操作', '体感（陀螺仪）', 'on',
    [new Choice('on', '开'), new Choice('flip', '开（方向反了选这个）'), new Choice('off', '关')],
    '游戏会读手柄的六轴传感器（体感操作），这里用手机的陀螺仪代替；比赛里是否默认用体感还没核实。关：游戏拿不到六轴传感器，这种情况在马车上还没试过。只在游戏画面在前台时打开传感器'),
];

// The preset cards: only options this game uses, each preset with its own keys: 输出分辨率 only in 流畅, the one preset
// without an upscaler (the only case it counts). 均衡 is the defaults, so a first start shows it lit. A starting point
// (docs/review/shell-mkw-survey.md 2.3), not measured on this game yet: TODO(P4/P5) measure and adjust.
export const GAME_PRESETS: Preset[] = [
  new Preset('流畅', '不超分 · 输出 1920 · 游戏自带抗锯齿', ['upscaler', 'output_res', 'aa', 'bc_etc'],
    ['off', '1920', 'fxaa', 'fast']),
  new Preset('均衡', 'SGSR 超分 · 游戏自带抗锯齿', ['upscaler', 'aa', 'bc_etc'], ['sgsr', 'fxaa', 'fast']),
  new Preset('画质', 'FSR 超分 · 叠加 SMAA · 高质量 ETC2', ['upscaler', 'aa', 'bc_etc'], ['fsr', 'smaa', 'quality']),
];

// Shown while the game loads, one at a time.
export const TIPS: string[] = [
  '游戏中点屏幕顶部中间的小标签（或用返回手势）打开游戏菜单：返回游戏、设置、触屏按键、按键布局',
  '打开游戏菜单不会暂停比赛：比赛中先点“暂停”键（+），再打开菜单',
  '“漂移”键 = 加速 + R：一根拇指就能边加速边跳跃、漂移；只要 R 时用它左下方的小 R 键',
  '左右两边都有“道具”键（L、ZL），哪边顺手用哪边',
  '连接手柄后触屏按键会自动隐藏；在游戏菜单里可以强制显示',
  '每次开始游戏前都会自动备份存档，在“存档”页可以恢复',
  '“设置”里的预设可以一键切换流畅、均衡、画质',
  '不习惯赛车布局？在游戏菜单里把按键布局换成标准手柄（Y、−、十字键都在那里）',
];
