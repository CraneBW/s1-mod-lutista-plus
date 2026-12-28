# 胶片与监看开发索引

[操作与参数](PROJECT_SPEC.md) · [实帧和验收范围](PROJECT_STATUS.md) · [项目架构](../../ARCHITECTURE.md)

## 按功能查找

| 路径 | 关注点 |
| --- | --- |
| [扩展 SDK](../../firmware/abi/s1_imaging_abi.h) 和 [页面注册](../../firmware/core/s1_ui_mgr.c) | 保持旧 SDK 前缀，按结构长度判断服务。附加页保存自己的设置，不增加一级页签 |
| [照片分派](../../firmware/core/s1_photo.c) 和 [LUT 提供方](../../firmware/plugins/lut_plugin.c) | LUT 与胶片互斥，照片处理中拒绝配置替换。旧版 .S1L 的读取兼容性与新生成文件的校验 |
| [独立胶片引擎](../../features/film_optical/README.md) 和 [设备端胶片模块](../../firmware/plugins/film_sim_plugin.c) | 日常调色、光谱模型、外置配方、缓存和单张冲印 |
| [长按分派](../../firmware/core/s1_key.c)、[光学接口](../../firmware/abi/s1_optical_abi.h) 和 [菜单](../../firmware/core/s1_ui_mgr.c) | 快捷键沿用浮窗九项映射，检查按键冲突、系统与 LUT 总开关同步和配置恢复。旧版插件不显示预约键 |
| [按键测试](../../firmware/tests/test_lutista_host.c) 和 [冲印测试](../../firmware/tests/test_film_controls.c) | 构建时检查长按和松手、取景限制、预约与取消、准备任务复用、拍摄后保护 |
| [快门状态机](../../firmware/plugins/film_shutter.h) 和 [冲洗画面](../../firmware/core/s1_ui_film_strip.h) | 配方变动、自动准备、显式预约、单次消费和结果提示 |
| [EI](../../firmware/plugins/unlock_monitor.h) 和 [伪色与构图](../../firmware/plugins/tools_monitor.h) | 分别发布参数，互不清空对方的选择 |
| [监看状态](../../firmware/core/s1_monitor_state.h) 和 [显示提交](../../firmware/plugins/lut_monitor.h) | 检查本次设置对应的显示确认。待处理、已提交、已取用分开处理 |
| [画面叠加](../../firmware/core/s1_monitor_render.h) 和 [几何计算](../../firmware/core/s1_guides.h) | 只在取景可视区内绘制，限制每帧图元数 |
| [快捷栏](../../firmware/core/s1_quick.h) 和 [可选皮肤](../../firmware/plugins/ui_stock_plugin.c) | 焦点、收藏与列表索引共用，关闭快捷栏保留主菜单位置 |

## 可复跑的检查

从仓库根目录运行。构建需要 Python 3、GNU Make、宿主 GCC、ARM GNU 工具链及主项目构建依赖。双语布局检查使用 Pillow、fontTools 和 Noto Sans SC 可变字体。可设置环境变量 `S1_UI_FONT` 指向 `NotoSansSC-VF.ttf`。配置读取测试使用 pytest。

```sh
python3 -B tools/build_lutista.py
python3 -B .agents/skills/deploy-lutista-plus/scripts/verify_sd_card.py out/sd_card
build/film/film-prebake out/sd_card --all --check
python3 -B tests/test_ui_screenshots.py
python3 -B -m pytest -q tests/test_read_film_shot.py tests/test_read_monitor_snapshot.py tests/test_film_bundle.py
make -C features/film_optical host-test qemu-test
arm-none-eabi-nm -S --size-sort build/FILM_SIM.elf
```

最后一条命令配合 `build/FILM_SIM.map` 检查代码和静态数据。插件预算按载荷与对齐后的 BSS 跨度相加，不能只看磁盘文件大小。`qemu-test` 使用 `qemu-arm` 在 Cortex-A7 上运行算法对照。它不生成板级 LCD 截图。双语布局测试检查绘图指令和文本边界。

## 读取已保存的诊断

在机身结束处理、存储空闲后，通过「系统 → 立即保存全部配置到卡」保存状态。仿原厂菜单的保存项位于「系统 → 配置」。将已有的 `S1_UD_A.BIN` 和 `S1_UD_B.BIN` 放到同一台相机的本地副本目录。以下命令只读副本。

```sh
python3 -B tools/read_monitor_snapshot.py ./config-copy
python3 -B tools/read_film_shot.py ./config-copy --history
```

监看记录区分拒绝原因与最近一次取用。冲印记录区分准备、颜色、扩散和颗粒阶段。配置代号变化不代表新拍摄，缺失的记录不能当作零耗时。请勿公开上传整份机身配置或备份。
