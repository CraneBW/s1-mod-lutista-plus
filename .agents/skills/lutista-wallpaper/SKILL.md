---
name: lutista-wallpaper
description: 为 Lutista+ 背屏菜单制作或核验 MENUBG.S1B，指导用离线选图页、相机网页或读卡器换壁纸，排查背景发黑、裁切或不显示。适用于 UI_STOCK.S1P 的两套布局和可选的松下原厂菜单主列表。
---

# Lutista+ 菜单背景

此 Skill 与应用仓一起使用。下列命令从仓库根目录执行。使用用户指定的源图，不扫描相册。仅要求制作或教学时在本地完成，不写卡、不连接相机、不提交图片。

## 制作

- 需要手调裁切时，打开[单文件离线制作页](../../../tools/stock_menu/index.html)。点「选择图片」，拖动或用方向键移动，缩放后下载。预览区就是裁切范围。浏览器附加的编号要在复制前去掉。
- 用户交给你制作时，可直接用[转换脚本](../../../tools/stock_menu/pack.py)和带 LittleCMS 的 Pillow。先核对应用版本。配套的 v4 Core 和 UI_STOCK 使用「精细压缩」或 `--detail`。旧版或不确定时选「兼容亮版」或 `--bright`，命令行不带格式参数会生成暗版 v2。
- 输入为单张 JPG、PNG 或 WebP，最多 32 MiB、2400 万像素。接近 3∶2 的横图裁掉的边缘较少。工具按方向信息校正后等比铺满，透明区域按黑底处理。v4 先按 1024×682 背屏比例裁切，在电脑上预计算出 1024×512 纹理。检查器报告 1024×512 属正常现象。机内按 16 行解码 RGB565。显存受限时改用 32 列分条绘制，显示时铺满背屏。v2/v3 的 512×341 纹理需要放大两倍。要提升清晰度，请从原图重制。不同图片放不同目录。

```sh
mkdir -p build/wallpaper
dest=$(mktemp -d build/wallpaper/art-XXXXXXXX)
python3 -B tools/stock_menu/pack.py --detail "$image" "$dest/MENUBG.S1B"
python3 -B .agents/skills/lutista-wallpaper/scripts/check.py "$dest/MENUBG.S1B"
```

把 `image` 设成用户选择的路径。返回文件链接、格式和核验结果。已有成品时直接核验，改扩展名不能完成转换。

## 应用与排查

1. 按[传输说明](../../../docs/stock-wallpaper.md)选择无线网页的「相册与文件」或读卡器。在网页里先选正确的「SD 文件」或「CFB 文件」，进入 `LUTISTA` 后上传。两种布局共用启动卷上的 `LUTISTA/MENUBG.S1B`。
2. 实际替换须有用户授权并遵守项目的设备与画面核验要求。结合实际启动槽、设备容量和目录确认目标。有的双卡同名且同 UUID，不能靠卷标、盘符顺序或 UUID 猜测。有歧义先停。备份原图到电脑，只替换壁纸，不动核心、插件、配置或照片。读卡器写后同步，回读核对再安全弹出。可运行 `python3 -B .agents/skills/lutista-wallpaper/scripts/check.py "$card/LUTISTA/MENUBG.S1B" --compare "$dest/MENUBG.S1B"`。
3. 在仿原厂布局进入「CORE → 配置」，默认布局直接进入「CORE」。选「菜单背景 → 全透」或「轻遮罩」，用 BACK 正常退出保存，重开菜单。两种布局分别记住偏好。若还要显示在松下 MENU 的六个主列表，另在 CORE 打开「原厂菜单背景」，用 BACK 保存，回到照片模式再按 MENU。此项默认关闭，不随布局切换，取景和弹出选择器保持原样。
4. 新版在开机空闲时预读，重进菜单会复用仍有效的纹理，不按时间过期。无线换图后要立刻更新，可在当前布局将「菜单背景」设为「关闭」，再恢复原选项，按 BACK 退出后重新打开。也可重启相机。关机换卡不用额外操作。
5. 没显示时先核对实际卡上文件、文件名、长度、CRC 与当前布局。确认启动卷的 `LUTISTA/S1_PLUG.LST` 有未注释的 `UI_STOCK.S1P`，并确认配套插件可用。首次启用后重启。缺插件时参阅[部署说明](../deploy-lutista-plus/SKILL.md)，不要自行更新引导。若应用版本支持背景诊断，运行 `python3 -B -m tools.preview_log --background "$card"` 读取卡上已有记录。新版另用 `python3 -B -m tools.preview_log --original "$card"` 读原厂六个主列表的独立记录。检查报告中的纹理尺寸。「分条高清 32×512」表示同一工作图逐列复用，横向仍合成 1024 像素。128×86 等单张小图会明显变糊。优先使用对应版本的最大纹理，上次缩小尺寸仅用于诊断。保存配置后用 `python3 -B -m tools.preview_log --cache "$card"` 分辨命中显存、从内存重建还是重新读卡。原厂菜单与 Lutista+ 两种布局共享纹理。上机比较时，应从原厂列表直接进入应用，另测回到取景后再进。同次开机想重新尝试原尺寸，可关闭再开启当前布局背景并重开菜单。文件末尾不要再额外读一个字节来判断机身文件完整性。文件验证、QEMU 截图和实际屏幕显示应分别说明。
