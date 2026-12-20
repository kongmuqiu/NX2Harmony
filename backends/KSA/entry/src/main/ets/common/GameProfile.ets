// What differs between the games this shell runs: names, colours, where the game data lies, the on-screen keys and
// which settings the game uses. The rest of ets/ is meant to be the same in every game's project, but this copy is ahead
// of the other shells (OoT, Z-A, Tears of the Kingdom): SettingsModel, SettingsPanel, PhoneControls, TouchStick,
// GameMenu, SaveStore and SavesPanel read HIDDEN_SETTINGS, SETTING_OVERRIDES, GAME_PRESETS, stickLabels, swipeLook and
// layoutName from here, pages/Game.ets reads sceneFps and sceneKeyThread, and the settings types live in
// components/Settings/SettingTypes.ets. A project taking those files needs these in its own GameProfile; its old
// behaviour is kept by HIDDEN_SETTINGS = [], SETTING_OVERRIDES = [], GAME_PRESETS = [], stickLabels = ['移动', '视角'],
// swipeLook = true, layoutName = '游戏定制', sceneFps = 30 and sceneKeyThread = 'render|totk-walk|logic|totk-walk'
// (docs/review/shell-mkw-survey.md 13).
import { KeySpec } from '../components/Controls/KeySpec';
import { Choice, SettingOption, Preset } from '../components/Settings/SettingTypes';

export class GameProfile {
  static readonly title: string = '星之卡比 新星同盟';
  static readonly short: string = '新星同盟';
  static readonly version: string = '4.0.0';                            // v327680 (assets/expected-ksa-v327680.json)
  static readonly accent: string = '#FF6FAE';                           // Kirby's pink
  static readonly accent2: string = '#FFD447';                          // the Warp Star's yellow
  static readonly dataDir: string = 'game-ksa';                          // files/<dataDir>/romfs.bin
  static readonly seed: string = 'android/shaders/ksa327680/seed.vkpack';   // the Vulkan shader seed under files/
  // 4,041,792,076 bytes (prepared/ksa/romfs/index.json: 5,961 files, 3.76 GiB); the time is TOTK's ~95 MB/s (17 GB in
  // ~3 min) scaled, not measured on this game's first start.
  static readonly firstBoot: string = '第一次启动会校验约 4 GB 游戏数据，大约 45 秒；之后启动会快很多。';
  // Saves (components/Saves): each slot's progress file under the save root, as a pattern whose one group is the
  // slot number (no group: the game keeps one save at the root; '': not known yet, the save root counts as one save
  // when it has files); other files that mark a save root in an imported archive; an example for messages ('': not
  // known yet); the folder an export is zipped under (an import also finds the save root by it).
  // Kirby Star Allies keeps one file at the save root, savedata.dat (5,767,168 bytes), which holds the game's three save
  // files together (read from the phone's save after Green Gardens, 2026-11-30: files/android/user-data/save/<uid>
  // has nothing else), so it is one slot here, as Z-A's 'main'.
  static readonly saveSlot: string = 'savedata\\.dat';
  static readonly saveMarkers: string[] = [];
  static readonly saveExample: string = 'savedata.dat';
  static readonly saveZip: string = 'KSA saves';
  // The on-screen controls (components/Controls): the sticks' captions (left, right), whether the free screen right of
  // the keys is a swipe camera (the right stick by distance; a side-scroller has no camera to turn, so none), the name of
  // the game's own key layout (设置 触屏按键布局, the game menu).
  static readonly stickLabels: string[] = ['移动', '右摇杆'];
  static readonly swipeLook: boolean = false;
  static readonly layoutName: string = '卡比';
  // The scene the page reports to the system's game service (pages/Game.ets reportGameScene) beside the runtime's own
  // report (native-harmonyos/ohos/totk_napi.c gameperf_thread, ohos/ohos_gameperf.c); the system keeps whichever lands
  // last (oot-a103), so the two must agree. 60: Kirby's fixed present clock (title 60; stages 30 on the Mac at interval 1,
  // not checked against a Switch). The key threads are the runtime's starting pair; ohos_gameperf.c ksa_key_threads
  // later names g-main the logic thread when the engine submits from a render thread of its own.
  static readonly sceneFps: number = 60;
  static readonly sceneKeyThread: string = 'render|totk-walk|logic|totk-walk';
}

// The on-screen keys: Switch button bits (nn::hid), centre as fractions of the game area, size factor, ring colour,
// pill width (PhoneControls.ets; KeySpec.ets). The runtime ORs the bits of every finger held (frontend_ohos.c
// touch_merge_locked), so one key may hold two buttons.
// Kirby Star Allies, a 2.5D side-scroller held in both hands: the left thumb moves (the stick, PhoneControls: 0.15,
// 0.66 in this layout, above the stage's 1P portrait and health bar at 0.88-0.98 of the height; up enters a door) and has
// L on the left edge above it (0.28, clear of the stick and of the lives / stars at the top left); the right thumb rests
// on a large 跳跃/浮空 (A), with
// 攻击/吸入 (B) left-below it, 友情之心 (X) above it, a small Y up-left of it and 防御 (R) further left; 暂停 (+) and −
// at the top beside the game menu's tab. Checked on the Mac (nxnative dm/games/01007E3006DDA000/README.md:48-49): A
// jumps and floats, B attacks and inhales, X throws a Friend Heart, stick up enters a door, + pauses. The game's own
// controls pages (pause menu 关于卡比 1-3, read on the phone 2026-11-30, ksa-a12-stage) add: L / R guard (with the stick a
// dodge, in the air an air dodge), hold Y / − to dismiss a friend or drop the copy ability. So L is 防御 as R is (one
// for each thumb), and Y and − are 舍弃 (both work; Y sits under the right thumb). Menus: A confirms, B goes back, the
// stick or the D-pad moves. The other buttons (D-pad, ZL, ZR, stick clicks): 按键布局 标准手柄.
// Placement (731x338 vp, the narrowest area checked): 跳跃 keeps at least 27 vp from the right edge (the system's
// side-swipe back gesture), every key at least 25 vp from the next.
// HUD (16:9 picture with side bars, Green Gardens): lives and stars at x 0.10-0.17 / y 0.05-0.15, 1P portrait and health
// bar at x 0.12-0.29 / y 0.88-0.98; measure again if the picture goes full screen.
export const ACTION_KEYS: KeySpec[] = [
  new KeySpec('防御 L', 'shield', 64, 0.085, 0.28, 0.95, '#5B8CFF'),
  new KeySpec('跳跃/浮空 A', 'jump', 1, 0.915, 0.70, 1.35, '#35D07F'),
  new KeySpec('攻击/吸入 B', 'attack', 2, 0.80, 0.85, 1.15, '#FFC53D'),
  new KeySpec('友情之心 X', 'sparkle', 4, 0.90, 0.43, 0.95, '#FF6FAE'),
  new KeySpec('舍弃 Y', '', 8, 0.79, 0.60, 0.8, '#8A94A6'),
  new KeySpec('防御 R', 'shield', 128, 0.70, 0.78, 0.95, '#5B8CFF'),
  new KeySpec('−', '', 2048, 0.39, 0.085, 0.75, '', 1.12),
  new KeySpec('暂停', 'pause', 1024, 0.61, 0.085, 0.75, '', 1.12),
];

// Settings (components/Settings/SettingsModel.ets) this game has no use for: not shown, not compared by the presets
// and left out of env.txt, so the runtime's defaults hold (native-harmonyos/ohos/totk_napi.c). For Kirby Star Allies:
// 渲染分辨率 and 画面比例 are Kirby's own (SETTING_OVERRIDES below);
// 主机模式 stays handheld (the runtime reports the handheld controller only, and docked is not measured); 鸿蒙超级插帧
// has no reader; 划屏视角速度 drives the swipe camera this game does not have; the four 1.4.3 renderer reductions are
// read by Tears of the Kingdom's patches only.
export const HIDDEN_SETTINGS: string[] = ['console_mode', 'frame_gen', 'look_speed',
  'far_clamp', 'shadow_cascades', 'point_shadows', 'shadows'];

// This game's own version of a shell option (same key and group: its title, default, choices and note).
// 游戏帧率 (fps_cap): the game paces itself, asking for present interval 1 (nxnative dm/games/01007E3006DDA000/
// README.md:13); its title runs at 60, its stages at 30 on the Mac at interval 1, not checked against a Switch
// (README.md:38). The runtime fixes the cap, the guest vsync and the present clock at 60 (totk_napi.c), so there is
// nothing to choose. 超分辨率: no 鸿蒙空域超分 (XEngine) for Kirby: on its sRGB window XEngine encodes the already
// display-encoded picture again (a washed-out title, ksa-v3c / ksa-v3d, 2026-11-30; telling it the input is sRGB did not
// change that); a stored 'xeg' falls back to the default. 超分辨率 / 输出分辨率: with an upscaler the picture always goes
// out at the window's own size and TOTK_APP_WIDTH is not read (the upstream android/gfx/vk_present_policy.h
// vk_present_output_size, called from the overlay's vk_draw.c), so 输出分辨率 counts only with 超分辨率 关. 抗锯齿:
// TOTK_FXAA has no reader here, so 关 was the same as the game's own; SMAA runs on the game's output frame, UI included,
// before the upscaler (overlay vk_post.c). 体感: the game imports the six-axis calls (GetSixAxisSensorHandles,
// StartSixAxisSensor); which of its modes reads them is not checked yet, so 开 stays the default (the runtime's).
// (As Mario Kart World's project words them; not measured on this game yet.)
export const SETTING_OVERRIDES: SettingOption[] = [
  // 渲染分辨率: the stages' 3D size. The game's dynamic resolution sat at its 1120x630 minimum on this phone (its GPU
  // timer does not measure the phone, overlay/runtime/game_patches_ksa.c), so the default pins the handheld maximum,
  // 1280x720, the size of the game's own frame; 动态 is the game's controller. Written as TOTK_RENDER_RES, which
  // totk_napi.c turns into KSA_RES. Title, menus and the world map are 1280x720 either way.
  // 画面比例: the wide camera of overlay/runtime/game_patches_ksa.c (stage, world map, title, menus); the UI keeps its
  // 16:9 placement and shape (panes that reach a side reach the screen's side), movies stay 16:9 with side bars.
  new SettingOption('aspect', '画面', '画面比例', 'fill',
    [new Choice('fill', '全面屏'), new Choice('16:9', '16:9')],
    '全面屏：相机视野加宽到屏幕比例，铺满屏幕、没有左右黑边；界面仍按 16:9 摆放，影片保持 16:9'),
  new SettingOption('render_res', '性能', '渲染分辨率', '1280x720',
    [new Choice('1280x720', '1280×720'), new Choice('dynamic', '游戏动态')],
    '关卡 3D 画面的渲染尺寸。1280×720：固定为掌机的最高分辨率（和游戏的整帧一样），更清晰，GPU 多约 30%；游戏动态：游戏自己的动态分辨率，在这台手机上一直停在 1120×630'),
  new SettingOption('fps_cap', '性能', '游戏帧率', '60', [new Choice('60', '游戏控制')],
    '游戏自行控制帧率，标题画面约 60 帧，关卡目标约 30 帧。'),
  new SettingOption('upscaler', '画质', '超分辨率', 'sgsr',
    [new Choice('off', '关'), new Choice('fsr', 'FSR'), new Choice('sgsr', 'SGSR')],
    '把游戏输出的整帧画面（含界面）放大到屏幕原生分辨率，这时“输出分辨率”不起作用；关：按“输出分辨率”上屏，系统再拉伸到全屏。SGSR 每帧约 1.5 ms GPU，FSR 约 5～7 ms'),
  new SettingOption('aa', '画质', '抗锯齿', 'fxaa',
    [new Choice('fxaa', '游戏自带'), new Choice('smaa', '叠加 SMAA')],
    '游戏自带：不加处理；叠加 SMAA：在游戏输出的整帧画面（含界面）上、超分之前再做一遍 SMAA，边缘更干净，多一点 GPU 开销'),
  new SettingOption('output_res', '画面', '输出分辨率', 'native',
    [new Choice('1280', '1280'), new Choice('1920', '1920'), new Choice('native', '屏幕原生')],
    '只在“超分辨率”为“关”时生效：上屏图像的宽度，系统再拉伸到全屏；开超分时总是放大到屏幕原生分辨率'),
  new SettingOption('touch_layout', '操作', '触屏按键布局', 'custom',
    [new Choice('custom', GameProfile.layoutName), new Choice('standard', '标准手柄')],
    '卡比：跳跃、攻击、友情之心、防御按双手横握排好；标准手柄：Switch 原样的 A B X Y、十字键、肩键和 + −（游戏菜单里也能切换）'),
  new SettingOption('gyro', '操作', '体感（陀螺仪）', 'on',
    [new Choice('on', '开'), new Choice('flip', '开（方向反了选这个）'), new Choice('off', '关')],
    '游戏会读手柄的六轴传感器，这里用手机的陀螺仪代替；哪些玩法用到体感还没核实。只在游戏画面在前台时打开传感器'),
];

// The preset cards: only options this game uses, each preset with its own keys: 输出分辨率 only in 流畅, the one preset
// without an upscaler (the only case it counts). 均衡 is the defaults, so a first start shows it lit. Mario Kart World's
// starting point, not measured on this game yet: TODO measure and adjust.
export const GAME_PRESETS: Preset[] = [
  new Preset('流畅', '不超分 · 输出 1920 · 游戏自带抗锯齿', ['upscaler', 'output_res', 'aa', 'bc_etc'],
    ['off', '1920', 'fxaa', 'fast']),
  new Preset('均衡', 'SGSR 超分 · 游戏自带抗锯齿（全面屏关卡 GPU 每帧约 25 ms）', ['upscaler', 'aa', 'bc_etc'], ['sgsr', 'fxaa', 'fast']),
  new Preset('画质', 'FSR 超分 · 叠加 SMAA · 高质量 ETC2（全面屏关卡 GPU 每帧约 31 ms，接近 30 帧上限）', ['upscaler', 'aa', 'bc_etc'], ['fsr', 'smaa', 'quality']),
];

// Shown while the game loads, one at a time.
export const TIPS: string[] = [
  '游戏中点屏幕顶部中间的小标签（或用返回手势）打开游戏菜单：返回游戏、设置、触屏按键、按键布局',
  '打开游戏菜单不会暂停游戏：关卡里先点“暂停”键（+），再打开菜单',
  '摇杆往上推可以进门；“友情之心”（X）把敌人变成伙伴',
  '现在只支持单人游玩：伙伴由电脑控制，多人合作还不能用',
  '连接手柄后触屏按键会自动隐藏；在游戏菜单里可以强制显示',
  '每次开始游戏前都会自动备份存档，在“存档”页可以恢复',
  '“设置”里的预设可以一键切换流畅、均衡、画质',
  '要用十字键、ZL、ZR？在游戏菜单里把按键布局换成标准手柄',
];
