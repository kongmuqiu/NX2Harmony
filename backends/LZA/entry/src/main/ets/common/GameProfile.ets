// What differs between the games this shell runs: names, colours, where the game data lies and the on-screen keys.
// Everything else in ets/ is the same in every game's project.
import { KeySpec } from '../components/Controls/KeySpec';

export class GameProfile {
  static readonly title: string = '宝可梦传说 Z-A';
  static readonly short: string = '宝可梦 Z-A';
  static readonly version: string = '2.0.2';
  static readonly accent: string = '#8C7CFF';
  static readonly accent2: string = '#FF7EB6';
  static readonly dataDir: string = 'game-za';                           // files/<dataDir>/romfs.bin
  static readonly seed: string = 'android/shaders/za202/seed.vkpack';   // the Vulkan shader seed under files/
  static readonly firstBoot: string = '第一次启动会校验约 6 GB 游戏数据，大约 1 分钟；之后启动会快很多。';
  // Saves (components/Saves): each slot's progress file under the save root, as a pattern whose one group is the
  // slot number (no group: the game keeps one save at the root); other files that mark a save root in an imported
  // archive; an example for messages; the folder an export is zipped under.
  static readonly saveSlot: string = 'main';
  static readonly saveMarkers: string[] = ['backup'];
  static readonly saveExample: string = 'main';
  static readonly saveZip: string = 'Z-A saves';
}

// Adventure layout. The game owns the action mapping; keep all sixteen
// controller bits identical to StandardKeys. The two stick clicks are above
// the dialogue band. The secondary captions describe exploration controls.
// Reserve the map and district caption. Keep the ball trigger clear of street captions.
export const ACTION_KEYS: KeySpec[] = [
  new KeySpec('ZL 锁定', '', 256, 0.212, 0.093, 0.98, '#C1AEFF'),
  new KeySpec('L 回正', '', 64, 0.295, 0.093, 0.90, '#A6B8D1'),
  new KeySpec('上', 'dpad_up', 8192, 0.128, 0.374, 0.72),
  new KeySpec('左', 'dpad_left', 4096, 0.049, 0.475, 0.77),
  new KeySpec('右', 'dpad_right', 16384, 0.207, 0.475, 0.77),
  new KeySpec('下', 'dpad_down', 32768, 0.128, 0.575, 0.72),
  new KeySpec('L3 蹲下', '', 16, 0.292, 0.669, 0.84),
  new KeySpec('R3 进化', '', 32, 0.724, 0.687, 0.84),
  new KeySpec('ZR 投球', '', 512, 0.872, 0.234, 1.00, '#FFC6A8'),
  new KeySpec('R', '', 128, 0.951, 0.234, 0.91, '#A6B8D1'),
  new KeySpec('X 菜单', '', 4, 0.852, 0.391, 0.98, '#87ACFF'),
  new KeySpec('Y 翻滚', '', 8, 0.764, 0.521, 0.98, '#60DCBF'),
  new KeySpec('A 互动', '', 1, 0.940, 0.521, 1.08, '#FF819F'),
  new KeySpec('B 冲刺', '', 2, 0.852, 0.693, 1.00, '#FFCE68'),
  new KeySpec('− 拍照', '', 2048, 0.398, 0.085, 0.82, '#A6B8D1', 1.49),
  new KeySpec('+ 地图', '', 1024, 0.638, 0.085, 0.82, '#A6B8D1', 1.49)
];

// Short tips for the actions available on this port.
export const TIPS: string[] = [
  '探索时按 A 互动，按 B 冲刺，按 Y 翻滚，按 X 打开主菜单。',
  '按住 ZL 锁定目标，战斗时用 A、B、X、Y 选择对应招式。',
  '按住 ZR 瞄准，松开投球。方向键左右切换，上键派出，下键收回。',
  '右侧空白处滑动可转动镜头，按 L 回正。顶部菜单可切换到双摇杆。',
  '首次进入时在游戏内选语言。已有进度的语言跟随存档。',
  '按键挡住画面时，点顶部标签切换触屏显示，也可以换回标准手柄布局。'
];
