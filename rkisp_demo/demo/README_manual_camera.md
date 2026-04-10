# manual_camera 使用说明

## 1. 文件位置

- 源码: `external/camera_engine_rkaiq/rkisp_demo/demo/manual_camera.c`
- 文档: `external/camera_engine_rkaiq/rkisp_demo/demo/README_manual_camera.md`

## 2. 功能概述

`manual_camera` 是一个基于 V4L2 + DRM + RKAIQ 的交互式相机示例程序，主要用于在 RK3588/RK3588S Linux 系统上做实时预览和手动图像调节。

当前已支持：

- AE 自动 / 手动快门 / 手动快门+ISO
- EV 曝光补偿
- AE Lock
- AWB 自动 / 手动预设
- AWB Lock
- 实时曝光信息显示
- 实时白平衡信息显示
- 防频闪 `Off / 50Hz / 60Hz`
- AF 自动 / 手动 / 单次对焦
- 锐化强度调节
- 当前预览帧拍照保存

## 3. 编译方法

### 3.1 Buildroot 方式编译

进入 `rockchip6.1/buildroot` 目录后执行：

```bash
make camera-engine-rkaiq-dirclean
make camera-engine-rkaiq
```

说明：

- `make camera-engine-rkaiq-dirclean` 用于清理旧的 `camera-engine-rkaiq` 构建结果。
- `make camera-engine-rkaiq` 用于重新编译 `camera-engine-rkaiq`，其中会包含 `manual_camera` 目标。

### 3.2 编译结果

编译成功后，`manual_camera` 会随 `camera-engine-rkaiq` 一起生成并安装到目标系统文件系统中。具体中间产物路径会随 Buildroot 输出目录变化，不建议写死依赖。

## 4. 运行前准备

如果要启用 RKAIQ 的 3A 和手动控制，运行前必须先停止系统自带的 3A 守护进程：

```bash
killall rkaiq_3A_server
```

否则 `manual_camera` 和 `rkaiq_3A_server` 会同时竞争 ISP/3A 资源，导致初始化失败或控制不生效。

## 5. 运行方法

### 5.1 基本运行

```bash
./manual_camera -d /dev/video0 --rkaiq
```

### 5.2 指定分辨率和格式

```bash
./manual_camera -d /dev/video0 -w 1920 -h 1080 -f NV12 --rkaiq
```

### 5.3 只采集固定帧数

```bash
./manual_camera -d /dev/video0 -c 300 --rkaiq
```

说明：

- `-d`/`--device`: 选择视频节点，例如 `/dev/video0`
- `-w`/`--width`: 图像宽度
- `-h`/`--height`: 图像高度
- `-f`/`--format`: 像素格式，例如 `NV12`
- `-c`/`--count`: 帧数，`-1` 表示无限循环
- `--rkaiq`: 启用 RKAIQ 控制
- `--help`: 打印命令行帮助

注意：

- 命令行里的 `-h` 表示 `height`，不是 `help`。
- 查看帮助请使用 `--help`。

## 6. 运行时按键

程序启动后，终端支持以下交互按键。

### 6.1 曝光相关

- `e`: 切换 AE 自动 / 手动快门
- `[`: 缩短快门时间
- `]`: 延长快门时间
- `-`: 降低 ISO
- `=`: 提高 ISO
- `j`: 降低 EV
- `k`: 提高 EV
- `l`: 切换 AE Lock
- `f`: 循环切换防频闪 `Off -> 50Hz -> 60Hz`

说明：

- `EV` 只在 `AE AUTO` 状态下会直接影响画面。
- `AE Lock` 只在 `AE AUTO` 状态下有效。

### 6.2 白平衡相关

- `w`: 切换 AWB 自动 / 手动预设
- `,`: 切到更冷的 AWB 预设
- `.`: 切到更暖的 AWB 预设
- `o`: 切换 AWB Lock

说明：

- 当前手动白平衡采用预设增益方式实现。
- `AWB Lock` 只在 `AWB AUTO` 状态下有效。

### 6.3 对焦相关

- `x`: 切换 AF 自动 / 手动
- `n`: 手动向近端调焦
- `m`: 手动向远端调焦
- `t`: 触发一次单次自动对焦

说明：

- 如果当前模组是定焦镜头，AF 相关接口可能不支持或无明显效果。

### 6.4 画质相关

- `r`: 降低锐化强度
- `y`: 提高锐化强度
- `s`: 保存当前帧到 `/tmp/` 下的 PPM 图片

说明：

- 当前锐化强度范围按 `0..100` 处理。
- 每次按键步进 `5`。
- `s` 按下后不是立即从键盘线程写文件，而是先置位一次抓拍请求，等下一帧 `VIDIOC_DQBUF` 成功后再把该帧保存到文件。

### 6.5 信息与退出

- `p`: 打印当前控制状态和实时 AE/AWB/AF 信息
- `h`: 打印按键帮助
- `q`: 退出程序

## 7. 拍照功能说明

`manual_camera.c` 中已经新增了抓拍保存逻辑，按下 `s` 后会把当前采集到的一帧保存到本地文件。

### 7.1 保存位置和文件名

- 保存目录：`/tmp/`
- 文件名前缀：`manual_camera_`
- 文件名格式：`manual_camera_YYYYMMDD_HHMMSS_mmm_seq.ppm`

其中：

- `YYYYMMDD_HHMMSS` 是本地时间戳
- `mmm` 是毫秒
- `seq` 是进程内递增序号，避免同一毫秒内重名

示例：

```bash
/tmp/manual_camera_20260410_153015_127_0.ppm
```

### 7.2 保存格式

- 输出文件格式为 `PPM`
- 实际写入的是 `P6` 二进制 PPM
- 文件内容是 24-bit RGB，不依赖额外图像库

这套实现主要面向调试验证，优点是简单直接，缺点是文件体积会明显大于 JPEG/PNG。

### 7.3 当前支持的输入像素格式

源码里拍照保存逻辑当前支持以下采集格式：

- `NV12`
- `YUYV`

处理方式是：

- `NV12` 时从 Y 平面和 UV 平面逐像素转换到 RGB
- `YUYV` 时从打包 YUV 数据逐像素转换到 RGB

如果当前采集格式不是这两种，程序会打印类似下面的错误：

```text
snapshot failed: unsupported pixel format xxxx
```

### 7.4 保存成功和失败提示

- 按下 `s` 时终端会先打印：`Snapshot requested.`
- 保存成功后会打印：`Snapshot saved: /tmp/manual_camera_xxx.ppm`
- 如果帧数据长度不足、格式不支持、文件创建失败或写文件失败，会打印 `snapshot failed: ...`

## 8. `p` 键输出说明

按下 `p` 后，程序会打印以下几类信息：

- `[CTRL]`: 当前控制状态总览
- `[AF-REAL]`: 当前 AF 模式、位置和镜头焦点范围
- `[AE-REAL]`: 当前实际快门、模拟增益、ISP 增益、总增益、ISO、亮度和收敛状态
- `[AWB-REAL]`: 当前 WB gain、CCT、CRI、LV 和 AWB 收敛状态

这些信息适合用于验证：

- EV 是否真正影响了自动曝光
- AE Lock 后快门/增益是否冻结
- AWB Lock 后白平衡是否稳定
- AF 是否真的切到了手动或自动模式

## 9. 常见问题

### 9.1 `--rkaiq` 打不开或控制不生效

优先检查是否已经执行：

```bash
killall rkaiq_3A_server
```

### 9.2 EV 调节后画面变化不明显

常见原因：

- 当前不在 `AE AUTO`，而是在手动曝光模式
- 当前场景曝光余量很小
- IQ 文件对 EV bias 的响应较弱

建议先按 `p` 检查当前模式，再观察 `[AE-REAL]` 的实际快门和增益变化。

### 9.3 AF 无效果

常见原因：

- 镜头模组本身是定焦
- 驱动没有导出可控 AF/VCM 能力

### 9.4 按了 `s` 但没有生成图片

优先检查：

- 程序是否仍在正常取流，只有在下一帧成功出队后才会真正保存
- 当前像素格式是否为 `NV12` 或 `YUYV`
- `/tmp/` 是否可写
- 是否有终端报错 `snapshot failed: ...`

如果只是按下 `s` 后立即退出，可能会因为还没等到下一帧而没有生成文件。

### 9.5 保存出来的图片比较大

这是当前实现的预期行为。因为拍照保存使用的是未压缩 `PPM(P6)`，分辨率越高，文件越大。

例如：

- `1920x1080` 的 RGB 数据理论大小约为 `1920 x 1080 x 3 = 5.93 MB`

## 10. 建议测试流程

建议按下面顺序验证功能：

1. 启动前执行 `killall rkaiq_3A_server`
2. 运行 `./manual_camera -d /dev/videoX --rkaiq`
3. 按 `p` 确认初始状态
4. 用 `e`、`[`、`]`、`-`、`=` 验证曝光控制
5. 用 `j`、`k` 验证 EV
6. 用 `w`、`,`、`.`、`o` 验证白平衡控制
7. 用 `x`、`n`、`m`、`t` 验证对焦
8. 用 `r`、`y` 验证锐化
9. 用 `f` 验证防频闪
10. 按 `s` 抓拍一张，确认 `/tmp/manual_camera_*.ppm` 已生成
11. 按 `p` 结合抓拍前后的画面观察当前控制是否符合预期

## 11. 备注

本程序是面向调试和功能验证的示例程序，不是完整产品形态的相机应用。后续如果继续扩展，建议保持“状态变量 + 单独控制函数 + `p` 状态打印”的结构，以便继续增加新的专业模式能力。

另外，当前拍照功能是从采集缓冲直接做软件色彩转换并输出 `PPM` 文件，适合调试，不等同于正式拍照链路。若后续要用于产品化，通常还需要继续补充：

- JPEG 编码或其他压缩格式输出
- 自定义保存目录和文件名
- OSD/元数据写入
- 连拍或定时拍照
- 对更多像素格式的支持
