# Film Optical Lab

DC-S1 / MC892 V2.40 的独立 C99 模块，包含 Classic 和光学色彩、17³/33³/65³ 插值、扩散、颗粒及缓存读验。运行接口见 [film_optical.h](film_optical.h)，外置包格式见 [film_pack_format.h](film_pack_format.h)。

## 构建和验证

从仓库根目录执行以下命令。`stage` 指向本机临时目录。

```sh
out="$PWD/features/film_optical/build"
stage="$out/sd-card"
make -C features/film_optical OUT="$out" cli
mkdir -p "$stage"
"$out/film-prebake" "$stage" --all
"$out/film-prebake" "$stage" --all --check

make -C features/film_optical OUT="$out" host-test
make -C features/film_optical OUT="$out" qemu-test
```

`cli` 只需宿主 GCC、ar 和 Make。`host-test` 还需 Python 3 和 POSIX 线程，检查文件格式、缓存命中/损坏、数值、缓冲边界和扩散。可用 `precache` 代替上面的生成及回读命令。`qemu-test` 使用 `arm-none-eabi-` 和 `qemu-arm -cpu cortex-a7`（可覆盖 `CROSS`、`QEMU_ARM`），比对宿主标量与 ARM NEON 的核心及条带测试日志。它不验证机身调度、实际缓存维护或屏幕。`all` 另构建两份运行静态库。

`--all` 生成 `LUT/FILM/STOCKS.F2P`（七个配方）、`LUT/CACHE33/`（Classic 与光学各七份）和 `LUT/CACHE65/`（光学七份）。只生成配方包可用 `--pack-only`。`--source` 接受兼容的外置配方包，目标中已有不匹配的配方包时拒绝覆盖。`--check` 读取并校验，不写文件。

运行库没有默认配方或烘焙网格。集成端从卡只读加载并验证配方包。缺包返回 `FO_PACK_MISSING`，高精默认关闭。不要把 `cli/` 或测试夹具链接进设备插件。回读测试会由 CLI 生成包。仅独立数值测试把该包嵌入测试程序。

## 配方来源

[film_reference.c](cli/film_reference.c) 保存七组离线配方。前五组沿用项目的 Classic 参数，Ektar 100 和 Tri-X 400 为新增风格。这些配方采用创意拟合，未使用实测胶片数据。光谱、染料、互易律和扫描曲线由 [make_rom.py](cli/make_rom.py) 生成 [film_rom.inc](cli/film_rom.inc)，可用 `make rom-check` 检查。

默认包大小为 17,024 B。SHA-256 为 `a3333b33cfaeec6f1c3a1ae38e30e0d6ba374b26ac9a3a6dac03bc8a666235f7`。
