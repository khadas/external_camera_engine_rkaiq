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

说明：

- 当前锐化强度范围按 `0..100` 处理。
- 每次按键步进 `5`。

### 6.5 信息与退出

- `p`: 打印当前控制状态和实时 AE/AWB/AF 信息
- `h`: 打印按键帮助
- `q`: 退出程序

## 7. `p` 键输出说明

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

## 8. 常见问题

### 8.1 `--rkaiq` 打不开或控制不生效

优先检查是否已经执行：

```bash
killall rkaiq_3A_server
```

### 8.2 EV 调节后画面变化不明显

常见原因：

- 当前不在 `AE AUTO`，而是在手动曝光模式
- 当前场景曝光余量很小
- IQ 文件对 EV bias 的响应较弱

建议先按 `p` 检查当前模式，再观察 `[AE-REAL]` 的实际快门和增益变化。

### 8.3 AF 无效果

常见原因：

- 镜头模组本身是定焦
- 驱动没有导出可控 AF/VCM 能力

## 9. 建议测试流程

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

## 10. 备注

本程序是面向调试和功能验证的示例程序，不是完整产品形态的相机应用。后续如果继续扩展，建议保持“状态变量 + 单独控制函数 + `p` 状态打印”的结构，以便继续增加新的专业模式能力。
