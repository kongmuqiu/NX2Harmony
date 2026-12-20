# Adjust HarmonyOS settings during play

[中文](in-game-settings.zh-CN.md)

Rebuild the same game revision with NX2Harmony 0.5.0 and install it over the corresponding app. Save your progress and keep a backup first. An update to the desktop tool alone leaves the app on the phone unchanged.

## Open the panel

- Press **X** in Pokémon Legends: Z-A or **Plus** in the other five titles, then tap **鸿蒙设置** near the top of the screen. The original press still reaches the game. Both the on-screen buttons and a connected controller can trigger the shortcut.
- Alternatively, use the system back gesture or the top handle and select **鸿蒙设置**. That route stays available after disabling the shortcut under **操作 → 游戏菜单快捷入口**.
- The panel belongs to the HarmonyOS app. The game keeps its own menus and settings. Pause in the game first if necessary. Opening the host panel by itself does not pause play.
- Controller input to the game is suspended while the panel is open. Tap **保存并返回** to save. The cancel button, close button, shaded area outside the panel, system back gesture or B on a connected controller discards the preview. Release any held buttons and let the sticks return to center before resuming.
- The **性能** tab includes the presets available for this title. **待重启** identifies a change that needs a restart. Select **继续游戏** to defer it. **立即重启** discards unsaved progress.

## Choose how the picture fits

**画面 → 画面范围** previews the final composition immediately.

| Option | Effect on a screen with a different aspect ratio |
| --- | --- |
| 保留全画面 | Keep the full picture at the intended ratio. This default can leave bars. |
| 等比铺满 | Center and crop to fill the display. Check map icons, subtitles and status indicators near the edges. |
| 拉伸铺满 | Fit the entire picture to the screen. Circles and characters can look wider or narrower. |

Tears of the Kingdom, Pokémon Legends: Z-A and Kirby Star Allies also have **画面比例** for their existing wide camera support. Try **全面屏** there and keep **保留全画面** for the final composition. Camera changes take effect on restart. Movies or parts of the interface can keep their original aspect ratio. Ocarina of Time, Mario Kart World and Samurai Warriors 5 use final image placement. Filling the screen in those games leaves the field of view unchanged.

Touch controls move inward when cutout or gesture area information is available. The stick range stays the same. **输出分辨率** controls output processing. Scene resolution is set by the game or by its specific rendering option.

In Pokémon Legends: Z-A, the wide view keeps the minimap, compass, location markers and district name together on the left. The full city map follows its separate layout. Mario Kart World's racing layout leaves room for the lap counter, items and track map. In both layouts, the pause button leaves room for the settings shortcut and performance panel.

## Local preparation and performance

Large local warmup lists retain startup states and make room for recently added scene states and repeated builds. Completion markers still refer to the original records. Explicit lists retain their order and validation. See [local rendering preparation](local-rendering.md).

Samurai Warriors 5 waits for graphics pipelines on first use even when warmup is off. For automatic lists of up to 512 entries, a worker recreates the pipeline objects at startup even when the previous session finished compiling them. Complete drawing also predicts upcoming pipelines. A new state can still cause a pause.

A 60 Hz menu can be followed by 30 fps gameplay. Compare the same route on first and repeat visits while moving, turning and fighting. Separate loading, cinematics, mission screens, dialogue and stationary views from gameplay samples.
