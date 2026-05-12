# `manual_camera` 使用说明

## 1. 文件位置

- 源码地址：https://github.com/khadas/external_camera_engine_rkaiq/tree/khadas-edges-6.1.y-v1.1.1_20240920_mamual_camera
- 源码: `camera_engine_rkaiq/rkisp_demo/demo/manual_camera.c`
- 文档: `camera_engine_rkaiq/rkisp_demo/demo/README_manual_camera.md`

## 2. 功能概述

`manual_camera` 是一个面向调试的交互式示例程序，集成了以下几类能力：

- V4L2 采集
- DRM 预览显示
- RKAIQ 手动控制
- 键盘交互
- 抓拍保存当前帧

当前代码支持的主要控制项：

- AE 自动 / 手动快门 / 手动快门+ISO
- EV 曝光补偿
- AE Lock
- AWB 自动 / 手动预设
- AWB Lock
- 防频闪 `OFF / 50Hz / 60Hz`
- AF 自动 / 手动 / 单次对焦
- 锐化强度调节
- 实时打印 AE/AWB/AF 状态
- 抓拍保存到 `/tmp/*.ppm`

## 3. 编译模式

`manual_camera.c` 通过编译宏 `MANUAL_CAMERA_MODE` 支持两种模式：

- `MANUAL_CAMERA_MODE_CAPTURE_DISPLAY`
  采集 + DRM 预览 + RKAIQ 控制
- `MANUAL_CAMERA_MODE_RKAIQ_ONLY`
  只保留 RKAIQ 控制，不做 V4L2 采集和 DRM 显示

当前默认值是MANUAL_CAMERA_MODE_RKAIQ_ONLY，如果需要修改模式可以在上一级的CMakeLists.txt中修改。


## 4. 编译方法

此代码在RK SDK中的external目录下，编译时可以在SDK中的 `buildroot` 目录执行：

```bash
make camera-engine-rkaiq-dirclean
make camera-engine-rkaiq
```

说明：
- `camera-engine-rkaiq-dirclean` 用于清理旧的编译产物
- `camera-engine-rkaiq` 会重新编译 `rkisp_demo` 及其相关示例

## 5. 运行前准备

如果要启用 `--rkaiq`，必须先停止系统里的 3A 守护进程：

```bash
killall rkaiq_3A_server
```

否则 `manual_camera` 里的 RKAIQ 上下文初始化可能失败，或者和系统 3A 竞争资源。

如果不加 `--rkaiq`，程序仍可运行采集/显示流程，但所有 AE/AWB/AF/锐化交互都会提示：

```text
[3A] rkaiq not available
```

## 6. 命令行参数

程序当前支持以下参数：

- `-d`, `--device`
  视频节点，默认 `/dev/video0`
- `-w`, `--width`
  分辨率宽，默认 `1920`
- `-h`, `--height`
  分辨率高，默认 `1080`
- `-f`, `--format`
  采集格式，默认 `NV12`
- `-c`, `--count`
  采集帧数，默认 `-1`，表示无限循环
- `--rkaiq`
  启用 RKAIQ 控制
- `--help`
  打印帮助

注意：

- 这里的 `-h` 是 `height`，不是 `help`
- 查看帮助请使用 `--help`
- `--format` 只是把前 4 个字符转成 `fourcc`，例如 `NV12`、`YUYV`

## 7. 运行示例

### 7.1 采集 + DRM 预览 + RKAIQ 控制

```bash
killall rkaiq_3A_server
./manual_camera -d /dev/video0 -w 1920 -h 1080 -f NV12 --rkaiq
```

### 7.2 指定只运行固定帧数

```bash
killall rkaiq_3A_server
./manual_camera -d /dev/video0 -c 300 --rkaiq
```

### 7.3 不启用 RKAIQ，仅做采集和显示

```bash
./manual_camera -d /dev/video0 -w 1920 -h 1080 -f NV12
```

### 7.4 RKAIQ-only 模式

如果程序编译为 `MANUAL_CAMERA_MODE_RKAIQ_ONLY`，则必须带 `--rkaiq` 运行：

```bash
killall rkaiq_3A_server
./manual_camera -d /dev/video0 --rkaiq
```

此模式不做本地取流和 DRM 预览，只提供键盘控制，此模式下's'按键抓拍功能不可用；

可以使用 `gst-launch-1.0` 或其他应用做预览。如：
```
gst-launch-1.0 -v v4l2src device=/dev/videoX io-mode=dmabuf \
! video/x-raw, format=NV12, width=3840, height=2160 \
! fpsdisplaysink video-sink=autovideosink sync=false text-overlay=false
```

## 8. 程序初始化流程

实际代码路径如下：

### 8.1 启用 `--rkaiq` 时

1. `init_rkaiq()`
2. `open_device()`
3. `init_format()`
4. `init_mmap()`
5. `initDrmDsp()`
6. `start_capturing()`
7. 进入主循环

也就是说，当前 `main()` 中的实现是先初始化 RKAIQ，再打开视频节点。

### 8.2 不启用 `--rkaiq` 时

1. 打印 RKAIQ 未启用提示
2. 直接进入 V4L2/DRM 初始化和主循环

## 9. 运行时按键

程序启动后支持以下交互按键。

### 9.1 曝光相关

- `e`
  切换 AE 自动 / 手动快门
- `[`
  缩短快门
- `]`
  延长快门
- `-`
  降低 ISO
- `=`
  提高 ISO
- `j`
  降低 EV
- `k`
  提高 EV
- `l`
  切换 AE Lock
- `f`
  循环切换防频闪 `OFF -> 50Hz -> 60Hz`

说明：

- 按 `e` 从自动切到手动时，进入 `MANUAL-S`
- 按 `[` 或 `]` 会应用手动快门
- 按 `-` 或 `=` 会切到 `MANUAL-SI`，即手动快门+ISO
- `AE Lock` 只在 `AE AUTO` 下有效
- 手动模式下调 EV 只会更新预设值，并打印提示，真正回到自动曝光时才体现其意义

### 9.2 白平衡相关

- `w`
  切换 AWB 自动 / 手动预设
- `,`
  切到更靠前的白平衡预设
- `.`
  切到更靠后的白平衡预设
- `o`
  切换 AWB Lock

当前内置 AWB 预设为：

- `Incandescent`
- `Warm Fluor`
- `Daylight`
- `Cloudy`
- `Shade`

默认预设是 `Daylight`。

说明：

- `AWB Lock` 只在 `AWB AUTO` 下有效
- 切到手动时，程序通过 `rk_aiq_uapi2_setMWBGain()` 写入预设增益

### 9.3 对焦相关

- `x`
  切换 AF 自动 / 手动
- `n`
  手动向近端调焦
- `m`
  手动向远端调焦
- `t`
  触发一次单次自动对焦

说明：

- 手动调焦前，如果当前不在手动模式，程序会先切到 `OP_MANUAL`
- 如果驱动取不到 `focus range`，会提示 `focus range unavailable`
- 定焦镜头、无 VCM、或驱动不支持 AF 的场景下，这些操作可能失败或无明显效果

### 9.4 画质和抓拍

- `r`
  降低锐化
- `y`
  提高锐化
- `s`
  请求抓拍一帧

说明：

- 锐化范围按 `0..100` 处理
- 每次步进 `5`
- `s` 并不是当场写文件，而是先置位 `g_snapshot_requested`
- 真正保存发生在下一次 `VIDIOC_DQBUF` 成功后

### 9.5 状态和退出

- `p`
  打印当前控制状态和实时信息
- `h`
  打印帮助
- `q`
  退出

## 10. `p` 键输出说明

按 `p` 会打印几类信息：

- `[CTRL]`
  当前控制状态摘要
- `[CTRL] manual ISO=...`
  仅在 `MANUAL-SI` 时额外打印
- `[AF-REAL]`
  当前 AF 模式、位置、焦距范围
- `[AE-REAL]`
  当前实际曝光结果
- `[AWB-REAL]`
  当前白平衡结果

`[CTRL]` 中常见字段含义：

- `AE=AUTO / MANUAL-S / MANUAL-SI`
- `ISO=AUTO / MANUAL`
- `EV=...`
- `Sharp=...`
- `AFlicker=...`
- `AWB=AUTO / MANUAL-P`
- `awb_preset=...`
- `AF=AUTO / MANUAL / SEMI`
- `shutter=...`

`[AE-REAL]` 中会打印：

- `shutter`
- `again`
- `isp_dgain`
- `total`
- `iso`
- `luma`
- `converged`
- `envLv`

`[AWB-REAL]` 中会打印：

- `gain=[r gr gb b]`
- `cct`
- `cri`
- `lv`
- `converged`

## 11. 抓拍功能说明

### 11.1 保存路径和命名规则

抓拍文件保存到：

```bash
/tmp/
```

文件名格式：

```bash
manual_camera_YYYYMMDD_HHMMSS_mmm_seq.ppm
```

例如：

```bash
/tmp/manual_camera_20260410_153015_127_0.ppm
```

### 11.2 保存格式

- 输出格式为二进制 `PPM(P6)`
- 像素格式为 `24-bit RGB`
- 没有 JPEG/PNG 压缩

因此文件会比较大，这属于当前实现的预期行为。

### 11.3 当前支持的抓拍输入格式

抓拍保存逻辑只支持：

- `NV12`
- `YUYV`

如果采集格式不是这两种，程序会报错：

```text
snapshot failed: unsupported pixel format xxxx
```

### 11.4 抓拍成功和失败提示

- 按下 `s` 后先打印：

```text
Snapshot requested.
```

- 成功保存后打印：

```text
Snapshot saved: /tmp/manual_camera_xxx.ppm
```

- 失败时会打印：

```text
snapshot failed: ...
```

常见失败原因：

- 当前格式不支持
- `bytesused` 长度不足
- `/tmp` 不可写
- 文件创建或写入失败
- 按下 `s` 后太快退出，还没等到下一帧出队
- 程序运行于MANUAL_CAMERA_MODE_RKAIQ_ONLY模式

## 12. 当前实现限制

这部分是从代码本身直接能看出的限制。

### 12.1 预览显示路径固定按 `NV12` 送给 DRM

在采集显示模式下，代码调用：

```c
drmDspFrame(..., DRM_FORMAT_NV12);
```

也就是说，DRM 显示路径当前按 `NV12` 处理。如果命令行指定成 `YUYV` 或其他格式，即使 V4L2 采集成功，显示也可能异常。

因此，当前推荐的预览格式仍然是：

```bash
-f NV12
```

### 12.2 抓拍和显示支持范围不同

- 显示路径当前默认按 `NV12`
- 抓拍路径支持 `NV12` 和 `YUYV`

所以“能抓拍”不代表“显示一定正确”。

### 12.3 没有自定义输出目录参数

抓拍输出目录当前写死为 `/tmp`，文件名也不可通过命令行配置。

### 12.4 没有压缩编码

抓拍直接输出 `PPM`，适合调试，不适合产品化存储。

### 12.5 没有连拍、录像、OSD、元数据封装

当前代码只实现了最基础的一帧抓拍和调参示例。

## 13. 常见问题

### 13.1 `--rkaiq` 初始化失败

优先检查：

```bash
killall rkaiq_3A_server
```

如果仍失败，再检查：

- `/etc/iqfiles` 是否存在对应 IQ 文件
- 传入的 `/dev/videoX` 是否确实绑定到目标 sensor

### 13.2 按键提示 `[3A] rkaiq not available`

说明当前没有可用的 `g_aiq_ctx`，常见原因：

- 运行时没有加 `--rkaiq`
- RKAIQ 初始化失败
- 在 `RKAIQ-only` 模式外部没满足运行条件

### 13.3 EV 调节后画面变化不明显

常见原因：

- 当前不是 `AE AUTO`
- 场景动态范围有限，AE 调整空间不大
- IQ 文件对 EV bias 的响应较弱

建议按 `p` 观察 `[AE-REAL]`。

### 13.4 AF 无效果

常见原因：

- 镜头是定焦
- 驱动没有导出 AF/VCM 控制能力
- 当前 sensor 模组不支持 `getFocusRange` / `setFocusPosition`

### 13.5 按 `s` 没有生成图片

优先检查：

- 程序是否仍在正常取流
- 是否真的又收到了一帧 `DQBUF`
- 当前格式是否为 `NV12` 或 `YUYV`
- `/tmp` 是否可写
- 终端是否出现 `snapshot failed: ...`
- 程序运行于MANUAL_CAMERA_MODE_RKAIQ_ONLY模式

### 13.6 `YUYV` 可以抓拍但显示不正常

这是当前实现限制。抓拍路径自己做了 `YUYV -> RGB` 转换，但 DRM 预览路径仍固定按 `NV12` 输出。

## 14. 建议测试流程

建议按下面顺序验证：

1. 执行 `killall rkaiq_3A_server`
2. 运行 `./manual_camera -d /dev/videoX -f NV12 --rkaiq`
3. 按 `p` 记录初始状态
4. 按 `e`、`[`、`]` 验证手动快门
5. 按 `-`、`=` 验证手动 ISO
6. 按 `j`、`k` 验证 EV
7. 按 `l` 验证 AE Lock
8. 按 `w`、`,`、`.`、`o` 验证 AWB
9. 按 `x`、`n`、`m`、`t` 验证 AF
10. 按 `r`、`y` 验证锐化
11. 按 `f` 验证防频闪
12. 按 `s` 抓拍，确认 `/tmp/manual_camera_*.ppm` 生成
13. 再按 `p` 对照实际参数变化

## 15. 后续可扩展方向

如果后面要继续增强这个示例，比较自然的扩展点有：

- 增加 `JPEG/PNG` 编码
- 支持自定义抓拍目录和文件名
- 让 DRM 显示路径匹配真实输入格式
- 增加连拍或定时抓拍
- 增加更多格式支持
- 输出 EXIF / AE / AWB 等元数据

当前版本更适合作为 RKAIQ 手动控制和基础预览抓拍的调试样例。
