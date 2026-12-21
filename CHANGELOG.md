# 更新记录 · Changelog

中文 · [English](#english)

版本号格式：主版本.次版本.修订。每个版本注明它能构建的游戏版本（见 `games.tsv`）。

## 0.5.4 · 2026-12-21 · 前台恢复、绘制顺序和设备选择

- 六款游戏切回前台后重新确认底部手势区域，避免虚拟摇杆和按键一直停在偏高的位置。挖孔区域仍按窗口实际读数避让。
- 处理会写入后续绘制所需数据的管线时，首次使用会等待创建完成。普通绘制仍可异步编译。首次遇到这些管线时可能有短暂停顿。
- 修复一维纹理或一维数组缺少绑定时使用二维占位图的问题。《战国无双 5》还会区分找不到纹理对象、三维槽位维度不符和其他视图问题，统计保留重复访问次数。
- 《王国之泪》会在自动预热的 1,024 项上限内，优先准备上次游玩时实际用到的前 768 项。顺序记录只保存在本机，校验失败会沿用原来的选择规则。
- 《马力欧赛车世界》会给上次游玩中近期用过的管线留出最多 256 个优先位置。启动清单仍为最多 4,096 项，已完成管线的重建上限仍为 1,024 项。
- 当多个调试连接同时出现时，桌面端会提示选择。可在「环境」页点「使用 USB」选定唯一可用的有线设备，失败时保留原选择。
- 六款游戏的支持版本不变。要更新手机上的游戏，请用相同包名和签名分别重新构建并覆盖安装。

## 0.5.3 · 2026-12-21 · 六款游戏的内存同步和管线预热

- 修复鸿蒙缓存内存池初始化后，CPU 旧数据可能覆盖 GPU 新写入内容的问题。初次复制通过游戏使用的共享缓冲区写入，复制前后与驱动同步。映射或同步失败时，保留原数据并改用导出缓冲区。
- 《星之卡比 新星同盟》和《王国之泪》会在自动预热时重新创建已选中的管线对象，减少进入关卡或读档时的等待。
- 《马力欧赛车世界》在本机预热时会优先重建最多 1,024 个常用管线对象，减少进入赛道时的集中等待。启动阶段的后台工作量会增加。
- 《时之笛》修复森林对话中计算着色器无法绑定虚拟存储缓冲区的问题。在「完整绘制」模式下，后台线程提前创建本次选中的管线对象，减少覆盖安装后首次进入森林时的集中等待。
- 六款游戏升级后，旧版已验证的预热进度会在下一次缓存保存时补齐配套清单。
- 修复本机预热后仍可能漏掉首次绘制的问题，例如首次打开《王国之泪》读档页时背景变黑。对已记录且必须重新编译的管线，先完成创建再绘制。首次进入场景时可能有短暂停顿。
- 六款游戏在切到后台时异步保存本机管线缓存。预热进度单独保留当时的清单，可在新记录追加或使用次数变化后继续恢复。手动指定的清单仍按原规则检查。
- 《战国无双 5》《时之笛》《马力欧赛车世界》《星之卡比 新星同盟》和《王国之泪》在释放原生内存池时沿用宝可梦的直接写入方式，减少临时映射和重复日志。写入中断后会重试，无法写完时重新复制整个范围，数据完整后才替换映射。
- 《宝可梦传说 Z-A》在「完整绘制」模式下会在后台提前重建本次自动预热选中的管线，减少进城和移动时的编译等待。
- 《宝可梦传说 Z-A》在切换道具和招式说明时只上传字库发生变化的连续行。保留原检查频率，最多为两张字库留出 8 MiB。存在待完成的 GPU 写入或无法安全复制时，沿用原上传方式。
- 《王国之泪》1.4.3 复用已经释放的 BC 和 ASTC 8×6 图像，减少打开地图、相机和返回场景时的重复上传。复用前检查内存池、排布和内容，显存紧张时回收。
- 大型 BC4 和 BC5 贴图未命中时可并行解码。运行中变化的 5120×5120 单通道贴图不再挤占本地缓存。旧缓存接近写满时，可额外使用最多 4 MiB 保存重复使用的小贴图。
- 工具版本显示在桌面窗口左上角，也可运行 `nx2h --version` 查看。安装说明改为从 Releases 的 Latest 下载完整包。
- 从 0.5.2 升级时，请使用新版后端分别重建要更新的游戏，保留原包名和签名后覆盖安装。六款游戏的支持版本不变。

## 0.5.2 · 2026-12-20 · 王国之泪相机识别

- 修复 1.4.3 相机能拍照却看不到目标框和名称的问题（#7）。仅在游戏读取对应的 4×4 识别纹理时写回。若 CPU 已经改写数据或内存池失效，就丢弃旧结果。
- 相机打开期间共用一个读回缓冲区，关闭后回收。日志分别统计无法跟踪的内存和检测到的变化。
- 使用新版工具重新构建并覆盖安装《王国之泪》即可，其余五款无需重装。

## 0.5.1 · 2026-12-20 · 桌面端手机连接

- 在「环境」中可以输入指定手机的无线调试地址，支持中文全角冒号。连接经手机响应确认后才生效。关闭软件或点「恢复原选择」即可结束本次选择。
- 断线重试只使用已选地址。不会切换到其他手机，也不会自动重放安装或推送命令。
- 顶栏、构建和环境页同步显示连接状态。断线后重新连上会保留用户的安装选项。
- 本次只更新 Windows 工具，沿用 0.5.0 的六款手机应用。无需重新构建已安装的游戏。

## 0.5.0 · 2026-12-20 · 游戏内设置与显示适配

游戏版本和适配状态沿用 0.4.0。需要重新构建手机应用。见[使用说明](docs/in-game-settings.zh-CN.md)。

- 六款游戏均可从原有菜单键旁的快捷入口、顶部菜单或系统返回手势进入鸿蒙设置。设置按游戏保存。触控与外接手柄在设置界面内隔离，避免退出时带入长按。
- 增加完整显示、等比裁切和拉伸三种显示方式，支持即时预览和取消恢复。摇杆和触控按钮避让屏幕挖孔与底部手势区域。
- 设置页区分保存即用和重启后生效的选项，保留启动页的预设。隐藏无效的场景分辨率和插帧选项，修正马力欧赛车世界浮窗误报辅助画面尺寸的问题。
- 本机预热为新场景和反复构建的管线预留位置。马力欧赛车世界的本机预热上限增至 4096 条，已有缓存的完成标记仍按原始索引核对。

- 宝可梦 Z-A 全面屏下的小地图底图、外圈、箭头、标记和区名使用相同的左侧位置基准。调整虚拟按键避让小地图和赛车圈数，切换设置分类时回到顶部。
- 宝可梦 Z-A 和王国之泪按着色器布局缓存描述符更新模板，按实际数据间距处理数组。宝可梦 Z-A 回收内存池时优先直接恢复数据，失败后按原流程完整复制。
- 可用的网格图形管线可以在下次启动时从本机已验证的来源重新建立。网格后端可预热符合条件的任务与网格计算模块，完整绘制模式会在使用它们时等待。首次遇到新状态仍可能出现长帧。
- 战国无双 5 默认由提交线程录制绘制命令。启用本机预热时，启动阶段会重新创建小型管线列表中的对象。首次使用时等待未完成的编译，避免跳过绘制。贴图转换继续并行。部分战斗中仍可能出现披风拉伸。
- 时之笛上传小型单通道文字贴图时，在确认没有待完成的 GPU 写入后保留本次提交的副本，降低快速翻页时读到下一页内容的风险。
- 马力欧赛车世界在支持加速一致颜色读取的 Maleoon 设备上，自动为可处理的单采样 SNORM8 目标启用着色器混合。绘制因目标格式或未映射区域被跳过时，单独记录原因。
- 六个后端的原生增量构建按 Clang 列出的输入内容、编译参数和目标文件内容校验缓存。恢复旧时间戳的源码或头文件后会正确重编译，编译失败也不会复用旧标记。第一次使用新版构建脚本会重编译旧缓存。
- 修正大内存场景下的诊断计数，较长的编译时间以秒显示。时之笛默认关闭每 3,000 帧一次的进程内存映射明细扫描，保留常规内存报告。

## 0.4.0 · 2026-12-20 · 运行时、缓存和桌面工具

沿用 0.3.0 的六款游戏和版本，状态见 `games.tsv`。

- 战国无双 5 会在录制器的命令或控制空间耗尽时请求新空间。仅在同一录制器复用命令存储区时，提前回收已同步回放且不再共享的单次命令记录。
- 除战国无双 5 的原有流程外，其他五款可按需在本机准备主贴图。马力欧赛车世界和王国之泪支持内嵌贴图，马力欧赛车世界和时之笛支持地形。转换包按切片校验。运行时可以回到原转换路径。
- 增加本机管线积累、预热和真实游戏帧间隔诊断。电脑端可查看缺失请求的目录统计、比较本机基线和导出汇总。请求完整写入才可见，所有游戏数据都留在玩家设备上。
- 宝可梦 Z-A 释放内存池时只检查可能相交的贴图。小型原生缓冲按大小复用，保留完整的数据恢复流程和 GPU 同步。
- 改善宝可梦 Z-A 宽屏场景的气泡、文字与雷达避让，重新检查字体图集。修正游戏控制帧率时的选项提示。增强选择调试设备、触控释放、前后台恢复和存档导入保护。
- [预转换、验证和发送方法](docs/local-rendering.zh-CN.md)。版本号代表源码进度，未承诺所有游戏、所有场景都能稳定 30 帧。

- 王国之泪 1.4.3 的桌面适配器会在暂存时将 .nsz 和 .xcz 扩展名统一为小写，原文件名保持不变。无法创建硬链接时，需要为临时副本预留空间。
- 宽屏说明和提示统一采用严格大于 1% 的判断。

## 0.3.0 · 2026-12-06 · 新增战国无双 5

- **能一键构建的游戏多了一个，是“优化中”**：**战国无双 5 1.03**（`010089A0117D4000`，更新 `010089A0117D4800` v196608；后端 `sw5_v196608`，文件夹 `backends/SW5`）。用本体的卡带镜像（`.xci`，文件名里要有 `[010089A0117D4000]`）、1.03 更新（`.nsz` 或 `.nsp`，文件名带 `[v196608]` 或不带版本；别的版本会被拒绝，并说出找到的是哪个版本）加 `prod.keys`。`.nsz` 在构建里用 NSZ 带哈希校验的 NCA 转换解压，有 [CORRUPTED] 的 NCA 就失败。有几张卡带镜像时，按卡带里的内容认出原版那张来用，改过的 MOD 卡带不用。系统字体从原版卡带镜像里取（它的更新分区带着全部五个字体 title），也可以从你主机导出的固件或另一张卡带取。它是 Switch 1 游戏，沿用星之卡比的主机层，适配层是 `ksa_v327680` 的子类。只在 20 GB 内存的手机（SGU-AL10）上测试过，战斗中约 30 帧，激烈的战斗里降到约 21 帧；任何手机都能装，内存比测试机少时，构建在签名前提示一句“运行中可能因内存不足闪退”，然后照常构建和安装。`.xcz` 和 eShop 版 `.nsp` / `.nsz` 的本体还不支持。
- **改写照移植时的做法跑等价检查**：和马力欧赛车世界、星之卡比不同，战国无双 5 的改写在玩家电脑上也跑模拟器等价检查（四个模块共几分钟），工具镜像 `nativegames-tools:1` 里没有 unicorn 时先给它加上；改写出的映像哈希同样必须与移植时记录的一致。
- **着色器种子在电脑上从头构建**（约 40 分钟），含 texbuf、整数顶点输入的变体和测试时从手机补翻的变体，构建会核对清单里的每个变体都进了种子。种子的清点用 nxnative 的 shader_split.py 读游戏的着色器，并按 nxnative 里塞尔达无双 灾厄启示录的档案（`dm/games/01002B00111A2000`，同一个 KTGL 引擎）核对，所以战国无双 5 也要用 nxnative；完整包里的 nxnative 多带了这份档案。种子构建用自己的 Docker 卷 `sw5-seed-nx2h`（约 21 GB），用完就删。
- **BC 纹理包在电脑上事先转好**（`bcpack.py build`，约 3.9 GB），手机玩的时候就不用再转换 BC 纹理。它要和测试时的那份逐字节相同；自检全部通过、只是字节不同时（新版工具镜像里的编译器可能选出别的 ETC2 块），照常使用，并提示一句它的 SHA-256；自检没通过就停下。
- **空间**：后端所在盘第一次构建约要 45 GB 空闲；Docker 所在的盘还要放得下合并时 16 GB 卡带的副本（卷 `nx2h-sw5-xci`，合并完就删）和种子的卷。手机上约占 21 GB（RomFS 约 9.9 GB，BC 纹理包约 3.9 GB，加上种子和其他）。
- **在手机上**：进战斗的读盘要几分钟；推送后的第一次启动要花约 2 分钟检查 RomFS；新关卡里种子还缺的着色器在玩的时候由手机翻译，第一次可能闪过黑色的轮廓或剪影。
- **后端导入**：`packaging/backend_import.py` 同样不导入 SW5 工程的开发记录（`docs/`，`native-harmonyos/mkw/` 下的 `review/`、`design-scripts/`、`flicker/`，`native-harmonyos/sw5/` 下的 `p3-controls/`、`selftest/`，以及 `tests/host/run_sw5_*`）。
- 安装说明、工作原理、AI 安装说明、README、`backends/README.md` 和 `THIRD_PARTY_NOTICES.md` 加上了这个游戏：需要的文件和文件名、磁盘和手机空间、`--game` 的 title ID，以及它的报错。

## 0.2.0 · 2026-12-03 · 新增马力欧赛车世界和星之卡比 新星同盟

- **能一键构建的游戏多了两个，都是“优化中”**：
  - **马力欧赛车世界 1.8.0**（Switch 2，`0400C3F00006E000`，更新 v917504；后端 `mkw_v917504`，文件夹 `backends/MKW`）：用含 1.8.0 更新的 Switch 2 版 NUP，只含更新的 NUP 即可；`prod.keys` 只用来取系统字体（从你自己的一张游戏卡带镜像或你主机导出的固件取）。只在 20 GB 内存的手机（SGU-AL10）上测试过，比赛中约 27 帧。任何手机都能装：手机内存比测试机少时，构建在签名前提示一句“运行中可能因内存不足闪退”，然后照常构建和安装。
  - **星之卡比 新星同盟 4.0.0**（`01007E3006DDA000`，更新 v327680；后端 `ksa_v327680`，文件夹 `backends/KSA`）：用含本体和 4.0.0 更新的 1G+1U 卡带镜像（`.xci`，文件名里要有 `[01007E3006DDA000]`）加 `prod.keys`。这张卡带不带系统字体，要从你自己的另一张游戏卡带镜像或你主机导出的固件取；这一步放在最前面，缺来源时在耗时的步骤之前就停下。卡带的本体和更新在电脑上的容器里合并（hactool 从 GitHub 上的源码编译）。关卡里稳定 30 帧（菜单里 60 帧）。`.xcz` 和 eShop 版 `.nsp` / `.nsz` 还不支持。
- **改写不在玩家电脑上重跑等价检查**：两个游戏改写出的映像哈希必须与移植时记录的一致才往下走；移植时已对这些映像跑过一次模拟器等价检查，同样的映像不再重跑，NX2Harmony 的构建也不用 unicorn（两个后端的 Dockerfile 仍装着它）。
- **着色器种子在电脑上从头构建**，含移植时从手机补翻的变体：马力欧赛车世界 291 个；星之卡比 60 个，另有 G-buffer 和整数顶点输入的变体。构建会核对清单里的每个变体都进了种子。每次种子构建用自己的 Docker 卷（`mkw-seed-nx2h`、`ksa-seed-nx2h`），用完就删。
- **空间**：后端所在盘第一次构建马力欧赛车世界约要 60 GB 空闲，星之卡比约 35 GB；手机上马力欧赛车世界约占 31 GB，星之卡比约 5 GB。
- **nxnative 和 zstd**：马力欧赛车世界和星之卡比也要用 nxnative（马力欧赛车世界用它的着色器工具；星之卡比的种子按它对这个游戏的档案核对全部着色器）。完整包里的 nxnative 多带了这两个游戏的档案（`dm/games/0400C3F00006E000`、`dm/games/01007E3006DDA000`）。构建马力欧赛车世界还要 zstd，“环境”页能装。
- **后端导入**：`packaging/backend_import.py` 不导入这两个工程的开发记录（`docs/`，以及 `native-harmonyos/mkw/` 下的 `review/`、`design-scripts/`、`flicker/`）：它们记着做它们的电脑和手机，也不参与构建，留在各自的游戏工程里。
- 安装说明、工作原理、AI 安装说明、README、`backends/README.md` 和 `THIRD_PARTY_NOTICES.md` 加上了这两个游戏：需要的文件和文件名、磁盘和手机空间、`--game` 的 title ID，以及它们的报错。

## 0.1.4 · 2026-11-19 · 一键安装 WSL 2，Docker Desktop 装好后接着启动

- **“环境”页新增「WSL 2（Docker Desktop 要用）」**：Docker Desktop 没在运行时才检查。没有 WSL 时 Docker Desktop 起不来（“WSL not installed”），Windows 11 24H2 自带的 wsl.exe 只会弹“按任意键安装”。检查读注册表和系统信息，不运行 wsl.exe；一键安装弹一次管理员确认，运行 `wsl --install --no-distribution`（太旧的用 `wsl --update`）。装完要重启电脑：这一项不算失败，进度里标“等重启电脑”，软件关掉再打开也记得，直到电脑重启过。
- **Docker Desktop 一行**：已安装但没在运行时写“可自动启动”和怎么打开它，不再叫你用 winget 安装；没装时一键安装装好后接着启动它，最多等 5 分钟。启动前先查要重启、缺 WSL、“虚拟机平台”没开、BIOS 没开虚拟化、Windows 的虚拟机监控程序没在运行，直接说出来；起不来时说明是 Server 服务被禁用、服务协议没接受，还是它打开后又退出了。winget 安装时已经接受的服务协议也认。也能找到装在别处（只给当前用户，或另选文件夹）的 Docker Desktop。
- 安装说明、AI 安装说明、README：WSL 2 由一键安装来装，你只要点确认、重启电脑；错误对照表加了上面这些提示。

## 0.1.3 · 2026-11-19 · 一键安装只走 winget 社区源

- **一键安装 Python、Docker Desktop（以及 Git、zstd、PowerShell、Java）加上 `--source winget`**：以前不指定源，winget 会连同微软商店源一起查；商店源会把服务器证书和固定值比对，玩家电脑上有加速器、杀毒软件的 HTTPS 扫描或代理替换了证书时，整次安装就以退出码 0x8A15005E（服务器证书与任何预期值都不匹配）失败，虽然要装的包本来就在 winget 社区源里。“环境”页、命令行和 `一键安装环境.cmd` 给玩家看的手动安装命令也都带上了 `--source winget`；安装说明的错误对照表加了这一行。

## 0.1.2 · 2026-11-18 · 后端源码进了本仓库

- **三个游戏后端的源码在本仓库的 `backends/` 里**：`NativeGames-harmonyos`（王国之泪）、`LZA`（Z-A）、`OOT`（时之笛），都是从各自工程导入的副本。游戏本身的工作仍在各后端自己的工程里做，再用 `packaging/backend_import.py` 导入；NX2 自己的改动记成补丁，放在维护者电脑上的 `backends/patches/`（不进提交：补丁里引着原工程被改掉的行）。`backends/SOURCES.tsv` 记着每个文件夹从哪来，并固定 totk-android 和 nxnative 的提交（这两个用时再取，不拷进来）；预编译的 libopus / libvpx 在 `backends/prebuilt-ohos`。说明见 [backends/README.md](backends/README.md)。
- **从源码运行，仓库旁边不用再放东西**：totk-android 由“环境”页克隆到 `backends/totk-android`；只有时之笛要的 nxnative 还得自己取，放到 `backends/nxnative` 或本仓库旁边。`nx2h.local.json` 的 `backends` 里以前记下的位置，只要那个文件夹还在就照旧优先；删掉这一项就改用 `backends/`。从源码运行时缺后端，提示改为用 git 恢复（`git checkout -- backends`），不再让人重新解压完整包。
- **完整包用已提交的后端来做**：`packaging/full_bundle.py` 取当前提交里的 `backends/`，`backends/` 下有没提交的改动就拒绝打包，并把这个提交记在包里的 `backends/NX2HARMONY-COMMIT.txt`。
- **发布前的检查**：libopus 重新编译，库里不再带打包电脑上的构建路径（代码和数据逐字节相同，只有源文件名字符串变了）；各后端的源码里不再出现打包电脑上的文件夹和维护者自己其他工程的名字；许可补全：打包好的软件在 `NX2Harmony.exe` 旁边多了 `licenses\` 文件夹（LGPL-3.0、GPL-3.0、Qt 的第三方声明、Qt / PySide6 源码的获取方式，以及 Python、PyInstaller、cffi、cryptography 的许可），各后端的 THIRD_PARTY_NOTICES 和应用里的许可文件夹现在列出了 d2r-mobile、nxnative、dav1d 和其他编进应用的部分（时之笛的应用里还缺 pokopia-native 的许可原文，Z-A 的应用里还缺生成的 Khronos Vulkan 枚举名表的）；不再带 opengl32sw.dll（Mesa 的软件 OpenGL，没用到）；提交钩子和 `.gitignore` 认得更多私密文件类型（`.npdm`、`.key`、`.env`、`.log`、`.pem` 等）。
- **Z-A 第一次构建能走完了**：最后一步「在手机上解包着色器」以前只打开了启动器，游戏运行时没启动，这一步会等满 15 分钟后失败；现在用 `--ps command start` 启动运行时，解包完会自己退出，再接着翻译着色器；电脑上翻译前读游戏代码的那一步也不再需要 Python 模块 capstone（新电脑上没有它，这一步会失败）。
- **0.1.0 和 0.1.1 的下载已撤下**：Releases 页面上只留 0.1.2，请用它。
- **更正 0.1.1 的说法**：王国之泪在一处空岛世界停住的问题没有修好，只是缓解了：默认双帧加上 told-fence 一致性检查之后，测试中没再出现，根本原因还不清楚。

## 0.1.1 · 2026-11-17 · 完整包上 Releases

- **完整包作为 Releases 附件发布**（`NX2Harmony-0.1.1-windows-x64-full.zip`）：打包好的软件，加上王国之泪、Z-A、时之笛三个后端的源码、固定提交的 totk-android、时之笛要用的那部分 nxnative 和预编译的 libopus / libvpx。不含任何游戏内容；打包前照常拦下会带出打包人信息的文件和没登记的图片。只要软件本体的也可以下 `NX2Harmony-0.1.1-windows-x64.zip`。
- **王国之泪的后端是 ng-fence4**：默认双帧（两帧并行），配有 told-fence 一致性检查，缓解了在一处空岛世界停住的问题（测试中没再出现，根本原因还不清楚）；需要时可在手机上的 env-dev.txt 里写 `TOTK_OHOS_SYNC_LAG=0` 回到单帧。
- 文档说明完整包从 Releases 下载；后端缺文件时的提示改为重新解压手上的完整包。

## 0.1.0 · 2026-11-17 · 第一个版本

- **桌面软件 NX2Harmony**（Qt / PySide6，PyInstaller 打成便携文件夹）和命令行 `nx2h.py setup / scan / build`：“游戏库”“构建”“环境”三页，设置和日志放在 exe 旁边的 `data\`。
- **能一键构建**：塞尔达传说 王国之泪 1.4.3（“已验证”）、塞尔达传说 时之笛 v131072（“优化中”：发现 bug，不再标“已验证”）、宝可梦传说 Z-A 2.0.2（“优化中”）。王国之泪的本体可以是卡带 XCI，也可以是 eShop 版 NSP / NSZ 或 XCZ（NSZ、XCZ 在构建里自动解压）。
- **识别游戏文件**：NSP / NSZ / XCI / XCZ / NUP，不需要密钥；图标先从游戏文件里取，取不到时按 title ID 联网取。
- **环境检查和一键安装**：Python 和 Docker Desktop 用 winget 装（Docker Desktop 第一次启动可能要装 WSL 2 或重启电脑，这一步由玩家来做）；构建时之笛时装 zstd；Git（要克隆 totk-android 参考仓库时）、PowerShell 7（没有预编译的 libopus、要自己编译时）和 Java（所用的 DevEco Studio 不带 Java 时）只在检查发现需要时才装；DevEco Studio 旁边有「打开下载页」按钮；检查后端工程、prod.keys、磁盘空间和手机。
- **签名**：每个游戏自动生成自己的包名，用玩家的华为账号在后台申请调试证书和 Profile；失败时可用 DevEco Studio 签。
- **安装和推送**：hdc 安装、标记为游戏、推送游戏数据（手机上已有的同一份跳过），构建期间手机保持亮屏。
- **完整包**（`packaging/full_bundle.py`）：打包好的软件、各后端的源码、固定提交的整个 totk-android、时之笛要用的那部分 nxnative、预编译的 libopus / libvpx，不含游戏内容；拷贝前拦下会带出打包人信息的文件和没登记的图片。
- 下载源的测速选择（`nx2h/mirrors.py`）已写好，默认关闭，等新电脑上实测后再打开。

<a id="english"></a>

## English

Versions are major.minor.patch. Each names the game versions it can build (see `games.tsv`).

### 0.5.4 · 2026-12-21 · Restoring controls, rendering order and device selection

- All six games recheck the gesture area on resume so the touch controls do not stay shifted upward. Display cutouts still use the window's reported bounds.
- A draw that can write data for later draws now waits for its pipeline on first use. Ordinary draws can still compile asynchronously. Some first uses may take longer.
- Empty one-dimensional textures and arrays now use matching placeholder images. Samurai Warriors 5 reports unresolved textures, mismatched 3D bindings and other view failures separately while retaining the total number of fallback bindings.
- Tears of the Kingdom prioritizes up to 768 pipelines used during the previous session within the existing 1,024-entry automatic warm-up budget. A missing or invalid local order file leaves the existing selection rules in place.
- Mario Kart World prioritizes up to 256 recently used entries within its existing budget of 1,024 pipeline rebuilds. The warm-up list still holds at most 4,096 entries.
- The desktop app distinguishes multiple debugging connections from a disconnected phone. Use **使用 USB** on the setup page to select a single responding USB device. An unsuccessful attempt leaves the current selection in place.
- Supported game versions remain unchanged. Rebuild each game you want to update and install it over the existing app using the same bundle name and signature.

### 0.5.3 · 2026-12-21 · Memory synchronization and pipeline warm-up for all six games

- Fix stale CPU cache lines overwriting newer GPU data after HarmonyOS pool initialization. The renderer synchronizes CPU access to the shared buffer on both sides of the initial copy. If mapping or synchronization fails, it retains the original bytes and retries with an exported buffer.
- Kirby Star Allies and Tears of the Kingdom rebuild selected pipeline objects during automatic warm-up to reduce stalls on entering a stage or loading a save.
- Mario Kart World rebuilds up to 1,024 frequently used pipeline objects during local warm-up to reduce stalls when entering a race. This adds background work at startup.
- Fix an unbound virtual storage buffer during forest dialogue in Ocarina of Time. Complete drawing mode now recreates the selected pipeline objects on background workers to reduce first-use stalls after an update.
- On all six games, the next cache save pairs verified progress from the old format with its matching list.
- Fix missing first draws after local warm-up, including a black background on the load screen in Tears of the Kingdom. If the driver needs to compile a previously recorded state again, the renderer waits before its first draw. Entering a scene can still cause a brief pause.
- All six games request an asynchronous pipeline cache save on entering the background. A separate copy of the list used at the last checkpoint preserves completed work as new records arrive or usage counts change. Explicit lists keep their existing validation rules.
- Samurai Warriors 5, Ocarina of Time, Mario Kart World, Kirby Star Allies and Tears of the Kingdom now use the same direct writes as Pokémon when restoring native memory pools. This avoids temporary mappings and cuts repeated logging. Interrupted writes retry. If a write cannot finish, a full copy completes before the mapping changes.
- In complete drawing mode, Pokémon Legends Z-A recreates the pipelines selected by automatic warm-up on a background worker to reduce compilation stalls in the city.
- Pokémon Legends Z-A uploads changed bands of its font atlas when switching item and move descriptions. The normal checks still run on every eligible submission. Two CPU copies use at most 8 MiB for pixels. Pending GPU writes or unavailable staging retain the existing upload path.
- Reuse idle BC and ASTC 8×6 images in Tears of the Kingdom 1.4.3. Pool, layout and content checks guard each reuse. Idle images are released under memory pressure.
- Decode large BC4 and BC5 misses in parallel. Keep the changing 5120×5120 atlas out of the persistent cache. A nearly full installation can store small recurring slices in a separate file of up to 4 MiB.
- Check the tool version in the top left of the app or run `nx2h --version`. Setup instructions now point to Latest in Releases.
- To upgrade from 0.5.2, rebuild each game you want to update with the new backend. Keep its bundle name and signing identity and install over the existing app. The supported game versions are unchanged.

### 0.5.2 · 2026-12-20 · Tears of the Kingdom camera recognition

- Fixed missing subject frames and names in the 1.4.3 camera (#7). Write back the small camera targets only on an exact read request. Discard stale results if CPU bytes changed or the pool registration expired.
- Reuse a single readback buffer while the lens is open and release it after use. Log untracked ranges separately from changes detected by the CPU watch.
- Rebuild Tears of the Kingdom and install it over the existing app. The other five titles are unchanged.

### 0.5.1 · 2026-12-20 · Desktop phone connections

- The setup page can select a wireless debugging endpoint for this session. Both colon widths are accepted. The phone must respond before the selection changes.
- Reconnection targets only the selected address. It never switches to another phone or replays installation and transfer commands.
- The header, build page and setup checks update together. Reconnecting preserves the user's install preference.
- This is a Windows-only update. The six phone apps from 0.5.0 do not need to be rebuilt.

### 0.5.0 · 2026-12-20 · In-game settings and display fit

The same six revisions and compatibility statuses as 0.4.0. Rebuild the apps on the phone. See [usage](docs/in-game-settings.md).

- Access the HarmonyOS settings panel through the game menu shortcut, top menu or system back gesture. Each app keeps its own settings. Controls held in the panel must be released before they can affect the game again.
- Preview a complete, cropped or stretched picture and cancel to restore the previous fit. Touch controls account for cutouts and the navigation gesture area.
- See which choices require a restart, apply presets during play and hide unsupported options. Mario Kart World's overlay now reports the main scene size instead of an auxiliary target.
- Reserve space in local warmup queues for newly visited scenes and repeatedly compiled states. Mario Kart World's local limit is now 4096. Completion checks still use the original cache slots.

- Keep the Z-A minimap, ring, pointer, markers and district name together on the left in wide mode. Move touch controls away from the radar and lap counter. Opening another settings category returns to the top.
- Cache layout-specific descriptor updates for Z-A and Tears of the Kingdom, respecting the element stride in arrays. Z-A can restore pool contents directly with a full copy fallback.
- Restore eligible mesh graphics pipelines from verified local sources. Prewarm supported task and mesh compute modules, with first-use waits in complete mode. Newly visited scenes can still stutter.
- Samurai Warriors 5 now records draws on the submission thread by default. Local warmup recreates small sets of graphics pipelines at startup and waits for unfinished builds on first use. Texture conversion stays parallel. Stretched cape geometry can still occur in some battles.
- Ocarina of Time keeps a submission-local copy of small CPU-written R8 labels after checking for pending GPU writes. This keeps a page change from replacing the bytes of a queued upload.
- Mario Kart World automatically blends supported single-sample SNORM8 targets in the shader on Maleoon devices with accelerated coherent colour reads. Render-target and sparse mapping skips are reported separately from missing programs.
- All six native builds check the contents of compiler dependencies, compile arguments and object files before reuse. Restoring older sources or headers now invalidates stale objects. A failed compile clears the old stamp. The first build refreshes caches from earlier versions.
- Use native-width memory diagnostics. Show long compile times in seconds. Ocarina of Time keeps normal memory reports and makes the per-mapping memory walk opt-in to prevent a periodic stall.

### 0.4.0 · 2026-12-20 · Runtime, local caches and desktop tools

The six supported game revisions are unchanged from 0.3.0. See games.tsv for status.

- Samurai Warriors 5 now asks for fresh command and control space when a recorder exhausts a grant. Reclaim completed single-use recordings when the same recorder reuses their backing storage. Retain shared, pending and unsubmitted handles.
- Extend optional PC texture preparation to the other five titles. Keep Samurai Warriors 5 on its own pipeline. Support extra embedded textures for Mario Kart World and Tears of the Kingdom and terrain for Mario Kart World and Ocarina of Time. Validate the pack index and individual slices and preserve live conversion.
- Add local pipeline collection, warm-up and real-present interval diagnostics. The desktop app can compare shader request metadata against a local baseline and export counts. Publish requests only after writing the complete file.
- Index Z-A texture lifetimes by address range. Reuse small native buffers with an exact size match after restoring the previous contents and waiting for the GPU.
- Improve projected speech panels and glyph atlas refresh in Z-A. Clarify frame-rate settings where the game controls pacing. Improve handset selection, touch release, lifecycle handling and safe save imports.
- See [local rendering](docs/local-rendering.md) for usage and limits. Performance depends on device and scene.

- The desktop adapter for Tears of the Kingdom 1.4.3 now stages .nsz and .xcz files with lowercase extensions, preserving the original filename. If a hard link is unavailable, it needs space for a temporary copy.
- The screen layout prompts and documentation now specify the strict 1% threshold.

### 0.3.0 · 2026-12-06 · Samurai Warriors 5

- **One more game builds in one click, Being optimized**: **Samurai Warriors 5 1.03** (`010089A0117D4000`, update `010089A0117D4800` v196608; backend `sw5_v196608`, folder `backends/SW5`). From the card image of the base game (`.xci`, with `[010089A0117D4000]` in its file name), the 1.03 update (`.nsz` or `.nsp`, with `[v196608]` or no version tag in its file name; another version is refused and named) and `prod.keys`. An `.nsz` is decompressed inside the build with NSZ's hash-verified NCA conversion, and a [CORRUPTED] NCA fails it. Of several card images the original one is recognized by its contents and taken; modded (MOD) copies are not used. The system fonts come from the original card image (its update partition carries all five font titles), or from firmware dumped from your own console or another card. A Switch 1 game on Kirby Star Allies' host: its adapter is a subclass of Kirby's. Tested only on a phone with 20 GB of memory (SGU-AL10), about 30 fps in battle, dipping to about 21 in heavy fights. Any phone can install it: on a phone with less memory than the tested one the build says before signing that the game may close itself while running when memory runs short, then builds and installs as usual. An `.xcz` and an eShop `.nsp` / `.nsz` base are not supported yet.
- **The rewrite runs the equivalence check, as the port did**: unlike Mario Kart World and Kirby Star Allies, Samurai Warriors 5's rewrite runs the emulator equivalence check on the player's PC too (several minutes for the four modules), and unicorn is added to the tools image `nativegames-tools:1` when it lacks it; the rewritten images must match the hashes the port recorded as well.
- **The shader seed is built on the PC from nothing** (about 40 minutes), with the texbuf and integer vertex-input variants and the variants the port filled from the phone in testing; the build checks that every listed variant is in the seed. The seed's inventory reads the shaders with nxnative's shader_split.py and checks them against nxnative's profile of Hyrule Warriors: Age of Calamity (`dm/games/01002B00111A2000`, the same KTGL engine), so Samurai Warriors 5 uses nxnative too, and the full package's nxnative carries that profile. The seed run works on a Docker volume of its own, `sw5-seed-nx2h` (about 21 GB), removed at the end.
- **An offline BC texture pack made on the PC** (`bcpack.py build`, about 3.9 GB), so the phone does not convert BC textures while playing. It must come out byte for byte as the tested pack; when its self-checks all pass but the bytes differ (a compiler in a newer tools image may pick other ETC2 blocks), it is used, with a note naming its SHA-256; failed self-checks stop the build.
- **Space**: a first build needs about 45 GB free on the backend's drive; Docker's drive also needs room for the merge's copy of the 16 GB card (the volume `nx2h-sw5-xci`, removed after the merge) and the seed's volume. On the phone it takes about 21 GB (the RomFS about 9.9 GB, the BC pack about 3.9 GB, the seed and the rest).
- **On the phone**: loading a battle takes a few minutes; the first start after a push spends about 2 minutes checking the RomFS; shaders a new stage still misses are translated on the phone while you play, and a brief black outline or silhouette can show the first time.
- **Backend import**: `packaging/backend_import.py` leaves out the SW5 project's development records as well (`docs/`, `review/`, `design-scripts/` and `flicker/` under `native-harmonyos/mkw/`, `p3-controls/` and `selftest/` under `native-harmonyos/sw5/`, and `tests/host/run_sw5_*`).
- The install guides, how it works, the AI install skill, the README, `backends/README.md` and `THIRD_PARTY_NOTICES.md` cover the game: the files and file names it takes, disk and phone space, its `--game` title ID and its error messages.

### 0.2.0 · 2026-12-03 · Mario Kart World and Kirby Star Allies

- **Two more games build in one click, both Being optimized**:
  - **Mario Kart World 1.8.0** (Switch 2, `0400C3F00006E000`, update v917504; backend `mkw_v917504`, folder `backends/MKW`): from the Switch 2 version's NUP holding the 1.8.0 update, and a NUP holding only the update is enough; `prod.keys` only for the system fonts (from one of your own game card images or firmware dumped from your own console). Tested only on a phone with 20 GB of memory (SGU-AL10), about 27 fps in races. Any phone can install it: on a phone with less memory than the tested one the build says before signing that the game may close itself while running when memory runs short, then builds and installs as usual.
  - **Kirby Star Allies 4.0.0** (`01007E3006DDA000`, update v327680; backend `ksa_v327680`, folder `backends/KSA`): from the 1G+1U card image holding the base game and the 4.0.0 update (`.xci`, with `[01007E3006DDA000]` in its file name) and `prod.keys`. This card carries no system fonts: they come from another of your own game card images or from firmware dumped from your own console, and that step runs first, so a missing source stops the build before the long steps. The card's base game and update are merged on the PC in a container (hactool built from its source on GitHub). A steady 30 fps in stages (60 in the menus). An `.xcz` and the eShop `.nsp` / `.nsz` are not supported yet.
- **No equivalence check of the rewrite on the player's PC**: both games' rewritten images must match the hashes the ports recorded before the build goes on; the ports ran the emulator equivalence check on those very images once, so it is not run again, and NX2Harmony's builds do not use unicorn (the two backends' Dockerfiles still install it).
- **Shader seeds built on the PC from nothing**, with the variants the ports filled from the phone in testing: 291 for Mario Kart World; for Kirby Star Allies 60, plus the G-buffer and integer vertex-input variants. The build checks that every listed variant is in the seed. Each seed run works on a Docker volume of its own (`mkw-seed-nx2h`, `ksa-seed-nx2h`), removed at the end.
- **Space**: a first build needs about 60 GB free on the backend's drive for Mario Kart World and about 35 GB for Kirby Star Allies; on the phone Mario Kart World takes about 31 GB and Kirby Star Allies about 5 GB.
- **nxnative and zstd**: Mario Kart World and Kirby Star Allies use nxnative too (Mario Kart World its shader tools; Kirby Star Allies' seed checks every shader against its profile of the game). The full package's nxnative carries these two games' profiles as well (`dm/games/0400C3F00006E000`, `dm/games/01007E3006DDA000`). Mario Kart World also needs zstd, which the Environment page installs.
- **Backend import**: `packaging/backend_import.py` leaves out the two projects' development records (`docs/`, and `review/`, `design-scripts/` and `flicker/` under `native-harmonyos/mkw/`): they name the PC and phone they were made with and take no part in a build, so they stay in the game projects.
- The install guides, how it works, the AI install skill, the README, `backends/README.md` and `THIRD_PARTY_NOTICES.md` cover the two games: the files and file names they take, disk and phone space, their `--game` title IDs and their error messages.

### 0.1.4 · 2026-11-19 · one-click WSL 2, and Docker Desktop started once installed

- **A new row on the Environment page, 「WSL 2（Docker Desktop 要用）」**, checked while Docker Desktop is not running. Without WSL Docker Desktop does not start ("WSL not installed"), and Windows 11 24H2's own wsl.exe only offers to install it on a key press. The row reads the registry and Windows' system information and never runs wsl.exe; the one-click install asks for administrator rights once and runs `wsl --install --no-distribution` (`wsl --update` for one too old). Windows must restart afterwards: that is not a failure, the progress marks it 等重启电脑 (wait for a restart), and the program remembers it across reopening until Windows has restarted.
- **The Docker Desktop row**: installed but not running, it says 可自动启动 (can start it) and how to open it, no longer to install it with winget; missing, the one-click install installs it and then starts it, waiting up to 5 minutes. Before starting it says what stops it (a restart due, WSL missing, the Virtual Machine Platform off, virtualization off in the firmware, the hypervisor not running); when it does not come up, whether the Server service is disabled, the service agreement not accepted, or it closed again. The agreement accepted by winget's install counts. A Docker Desktop installed for the current user only, or in another folder, is found too.
- The install guides, the AI install skill and the README: the one-click install installs WSL 2, you answer its prompt and restart Windows; the error tables have the messages above.

### 0.1.3 · 2026-11-19 · one-click installs from the winget source only

- **The one-click installs of Python, Docker Desktop (and Git, zstd, PowerShell, Java) add `--source winget`**: without a source winget searched the Microsoft Store source too, which checks its server certificate against fixed values; on a player's PC where an accelerator, an antivirus's HTTPS scanning or a proxy replaces certificates the whole install failed with exit code 0x8A15005E (the server certificate did not match any of the expected values), although the package is in the winget source. The commands the Environment page, the command line and `一键安装环境.cmd` give the player for a manual install carry `--source winget` too, and the install guide's error table has the row.

### 0.1.2 · 2026-11-18 · the backends' sources in this repository

- **The three game backends' sources are in this repository, under `backends/`**: `NativeGames-harmonyos` (Tears of the Kingdom), `LZA` (Z-A) and `OOT` (Ocarina of Time), each a copy imported from its own project. Work on a game itself is still done in that backend's own project and then imported with `packaging/backend_import.py`; NX2's own changes are kept as patches in `backends/patches/` on the maintainer's PC (not committed: they quote the projects' original lines). `backends/SOURCES.tsv` records where each folder comes from and pins totk-android and nxnative, which are fetched, not copied; prebuilt libopus / libvpx are in `backends/prebuilt-ohos`. See [backends/README.md](backends/README.md).
- **From a checkout nothing has to sit beside the repository any more**: the Environment page clones totk-android into `backends/totk-android`; only nxnative, for Ocarina of Time, is still yours to fetch, into `backends/nxnative` or beside this repository. A place remembered under `backends` in `nx2h.local.json` still comes first while that folder exists; remove the entry to use `backends/`. When a backend is missing from a checkout, the message now says to restore it with git (`git checkout -- backends`) instead of unpacking the full package again.
- **The full package is made from the committed backends**: `packaging/full_bundle.py` takes `backends/` as the current commit holds it, refuses when `backends/` has uncommitted changes, and names that commit in the package's `backends/NX2HARMONY-COMMIT.txt`.
- **Release checks**: libopus rebuilt so that no build path of the packing PC is inside (its code and data are byte for byte the same; only the source-file name strings changed); the backends' sources no longer name the packing PC's folders or the maintainer's other projects; licences completed: the packed app has a `licenses\` folder beside `NX2Harmony.exe` (LGPL-3.0, GPL-3.0, Qt's third-party notices, where to get the Qt / PySide6 sources, and the licences of Python, PyInstaller, cffi and cryptography), and the backends' THIRD_PARTY_NOTICES and in-app licence folders now list d2r-mobile, nxnative, dav1d and the other components compiled in (pokopia-native's text is still missing in Ocarina of Time's app, and the generated Khronos Vulkan name table's in Z-A's); opengl32sw.dll (Mesa's software OpenGL, unused) is no longer shipped; the pre-commit hook and `.gitignore` know more private file types (`.npdm`, `.key`, `.env`, `.log`, `.pem` and others).
- **Z-A's first build gets through**: its last step, unpacking the shaders on the phone, only opened the launcher and never started the game's runtime, so it waited 15 minutes and failed; it now starts the runtime (`--ps command start`), which unpacks, exits, and the shaders are translated; reading the game's code before the translation no longer needs the Python module capstone (a new PC has none, and the step failed).
- **The 0.1.0 and 0.1.1 downloads are withdrawn**: the Releases page keeps 0.1.2 only; use it.
- **Correction to 0.1.1**: Tears of the Kingdom's world stopping at a sky-island spot was not fixed but mitigated: with two frames in flight by default and the told-fence consistency check it did not come back in testing, and its cause is not known.

### 0.1.1 · 2026-11-17 · the full package on Releases

- **The full package is a Releases asset** (`NX2Harmony-0.1.1-windows-x64-full.zip`): the packed app plus the sources of the three backends (Tears of the Kingdom, Z-A, Ocarina of Time), totk-android at the pinned commit, the parts of nxnative that Ocarina of Time runs and prebuilt libopus / libvpx. No game content; files that would tell who packed it and pictures nobody has reviewed are refused as before. The app alone is `NX2Harmony-0.1.1-windows-x64.zip`.
- **Tears of the Kingdom's backend is build ng-fence4**: two frames in flight by default, with a told-fence consistency check that mitigates the world stopping at a sky-island spot (it did not come back in testing; its cause is not known); `TOTK_OHOS_SYNC_LAG=0` in the env-dev.txt file on the phone goes back to one frame.
- The docs say the full package comes from the Releases page; when a backend file is missing, the messages say to unpack the player's full package again.

### 0.1.0 · 2026-11-17 · first version

- **NX2Harmony desktop app** (Qt / PySide6, packed by PyInstaller as a portable folder) and the command line `nx2h.py setup / scan / build`: Library (游戏库), Build (构建) and Environment (环境) pages; settings and logs in `data\` beside the exe.
- **One-click builds**: The Legend of Zelda: Tears of the Kingdom 1.4.3 (Verified), The Legend of Zelda: Ocarina of Time v131072 (Being optimized: a bug turned up, so it is no longer marked Verified), Pokémon Legends: Z-A 2.0.2 (Being optimized). Tears of the Kingdom's base game may be the card XCI, the eShop NSP / NSZ or an XCZ (NSZ and XCZ are decompressed inside the build).
- **Game files recognized** without keys: NSP / NSZ / XCI / XCZ / NUP; icons from the game files first, else looked up online by title ID.
- **Environment checks and one-click installs**: Python and Docker Desktop through winget (Docker Desktop's first start may ask for WSL 2 or a restart, which the player does); zstd for Ocarina of Time; Git (to clone the totk-android reference), PowerShell 7 (to build libopus when no prebuilt one is there) and Java (when the DevEco Studio in use has none of its own) only when the checks find them needed; an 「打开下载页」 (open the download page) button for DevEco Studio; checks for the backend projects, prod.keys, disk space and the phone.
- **Signing**: every game gets its own bundle name; a debug certificate and profile are requested in the background with the player's Huawei account; DevEco Studio signing as the fallback.
- **Install and push**: hdc install, marked as a game, game data sent (what the phone already has is skipped), the phone's screen kept on during the build.
- **Full package** (`packaging/full_bundle.py`): the packed app, the backends' sources, the whole totk-android tree at the pinned commit, the parts of nxnative that Ocarina of Time runs, prebuilt libopus / libvpx, no game content; files that would tell who packed it and pictures nobody has reviewed are refused before anything is copied.
- Download-source selection by speed test (`nx2h/mirrors.py`) is written but off until it has been tested on a fresh PC.
