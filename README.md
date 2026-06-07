# ESP32 LVGL Music Player

这是一个基于 ESP-IDF + LVGL 的 ESP32 触摸屏音乐播放器示例。当前硬件使用 ST7796S 480x320 SPI 屏、XPT2046 触摸、SPI TF 卡和 PCM5102A I2S DAC，支持从 TF 卡扫描并播放 WAV / FLAC 文件。

## 功能

- ST7796S 480x320 横屏显示
- LVGL 9.5 UI
- XPT2046 电阻触摸
- TF 卡 SPI 挂载
- WAV PCM 解码
- FLAC 解码
- PCM5102A I2S 音频输出
- 可选 ESP32 internal DAC 输出
- 播放 / 暂停 / 上一首 / 下一首 / 音量调节
- 播放进度、采样率、位深、声道信息显示
- FATFS UTF-8 中文文件名支持
- 歌曲名中文字体显示

## 硬件连接

### ST7796S 屏幕

| 信号 | GPIO |
| --- | --- |
| TFT_SCLK | GPIO14 |
| TFT_MOSI | GPIO13 |
| TFT_MISO | GPIO12 |
| TFT_CS | GPIO15 |
| TFT_DC / RS | GPIO2 |
| TFT_RST | 未连接，上电自动复位 |
| TFT_BL | GPIO27 |

屏幕分辨率在 [st7796s.h](/Users/wenbin/Projects/esp-idf/lvgl-esp32/main/display/st7796s.h) 中定义为 `480x320`。

### XPT2046 触摸

| 信号 | GPIO |
| --- | --- |
| CLK | GPIO14 |
| DIN / MOSI | GPIO13 |
| DOUT / MISO | GPIO12 |
| CS | GPIO33 |
| IRQ | GPIO36 |

触摸与屏幕共用 SPI 信号线，单独使用 CS。

### TF 卡

| 信号 | GPIO |
| --- | --- |
| CLK | GPIO18 |
| MOSI | GPIO23 |
| MISO | GPIO19 |
| CS | GPIO5 |

挂载点为 `/sdcard`。播放器会扫描：

- `/sdcard`
- `/sdcard/music`

### PCM5102A I2S

| 信号 | GPIO |
| --- | --- |
| DIN | GPIO21 |
| BCK | GPIO22 |
| LRCK | GPIO26 |

默认音频输出模式是 PCM5102A I2S。

### ESP32 内置 DAC 可选模式

内置 DAC 模式使用 GPIO26。该模式保留用于调试或无外置 DAC 场景，音质和抗噪能力不如 PCM5102A I2S。

## 目录结构

```text
main/
  app/            app_main 入口
  audio/          播放器、WAV/FLAC decoder、音频输出
  board/          板级 GPIO 定义
  display/        ST7796S + LVGL port
  storage/        TF 卡挂载
  touch/          XPT2046 触摸
  ui/             LVGL UI
  ui/fonts/       自定义中文字体
docs/
  lvgl-font-making-guide.md
```

## 构建环境

当前工程使用：

- ESP-IDF 5.5.2
- LVGL 9.5.0
- ESP32

如果 shell 中没有 `idf.py`，先加载 ESP-IDF 环境：

```bash
. $IDF_PATH/export.sh
```

或使用本机 ESP-IDF 安装路径：

```bash
. /Users/wenbin/.espressif/v5.5.2/esp-idf/export.sh
```

## 构建与烧录

```bash
idf.py set-target esp32
idf.py build
idf.py -p /dev/ttyUSB0 flash monitor
```

macOS 下串口名可能类似：

```bash
idf.py -p /dev/tty.usbserial-XXXX flash monitor
```

退出 monitor：

```text
Ctrl + ]
```

## 分区表

当前使用自定义分区表 [partitions.csv](/Users/wenbin/Projects/esp-idf/lvgl-esp32/partitions.csv)：

```csv
# Name,   Type, SubType, Offset,  Size, Flags
nvs,data,nvs,0x9000,0x6000,
phy_init,data,phy,0xF000,0x1000,
factory,app,factory,0x10000,0x3F0000,
```

扩大 app 分区是为了容纳 FLAC 解码和较完整的中文字体。最近一次验证中，app bin 大小约 `0x20bca0`，`0x3f0000` app 分区仍有约 48% 空间。

## 音频输出模式

在 menuconfig 中选择：

```bash
idf.py menuconfig
```

路径：

```text
Music player
  Audio output mode
```

可选项：

- `I2S PCM5102A`：默认，推荐
- `ESP32 internal DAC`：GPIO26 模拟输出

对应 Kconfig 文件：[main/Kconfig.projbuild](/Users/wenbin/Projects/esp-idf/lvgl-esp32/main/Kconfig.projbuild)。

## TF 卡音乐文件

支持格式：

- `.wav`
- `.flac`

会过滤 macOS 自动生成的隐藏资源文件，例如：

- `._xxx.wav`
- `._xxx.flac`
- `.DS_Store`

建议目录：

```text
/sdcard/music/
  01-歌曲名.wav
  02-歌曲名.flac
```

中文文件名需要 FATFS UTF-8 配置，当前已写入 [sdkconfig.defaults](/Users/wenbin/Projects/esp-idf/lvgl-esp32/sdkconfig.defaults)。

## 中文字体

当前歌曲名使用自定义中文字体：

```text
main/ui/fonts/lv_font_source_han_sans_sc_14_full.c
```

覆盖范围：

- ASCII
- 中文标点
- 基本 CJK 汉字 `U+4E00-U+9FFF`
- 全角字符

字体制作和裁剪说明见：[lvgl-font-making-guide.md](/Users/wenbin/Projects/esp-idf/lvgl-esp32/docs/lvgl-font-making-guide.md)。

## 关键配置

[sdkconfig.defaults](/Users/wenbin/Projects/esp-idf/lvgl-esp32/sdkconfig.defaults) 中保留了当前工程依赖的重要默认项：

```ini
CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_240=y
CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ=240

CONFIG_FATFS_LFN_HEAP=y
CONFIG_FATFS_MAX_LFN=255
CONFIG_FATFS_CODEPAGE_936=y
CONFIG_FATFS_CODEPAGE=936
CONFIG_FATFS_API_ENCODING_UTF_8=y

CONFIG_LV_FONT_FMT_TXT_LARGE=y
CONFIG_LV_USE_FONT_COMPRESSED=y
```

其中：

- CPU 240MHz 用于改善 FLAC 解码性能
- FATFS UTF-8 用于中文文件名
- LVGL large / compressed font 用于较大的中文字体

## 常见问题

### 中文歌名无法识别

检查：

- TF 卡文件名是否为正常 UTF-8 / 长文件名
- `CONFIG_FATFS_API_ENCODING_UTF_8=y`
- `CONFIG_FATFS_CODEPAGE_936=y`
- 文件是否不是 `._xxx` 这类隐藏资源文件

### 中文显示方块

说明字体字库没有包含该字符，或该 label 没有使用中文字体。裁剪和补字方法见字体手册。

### FLAC 播放卡顿

建议：

- 使用 PCM5102A I2S 输出
- 保持 CPU 240MHz
- 优先使用 44.1kHz / 16-bit FLAC
- 避免码率过高的 FLAC

ESP32 可以解码 FLAC，但余量有限，高码率或复杂压缩参数会明显吃 CPU。

### I2S 只有噪声没有音乐

检查：

- PCM5102A `DIN/BCK/LRCK` 是否接对
- 线是否过长，I2S 对飞线质量比较敏感
- PCM5102A `XSMT` 是否拉高
- `FMT/FLT/DEMP` 是否符合模块要求
- 当前是否选择了 `I2S PCM5102A` 输出模式

### app 分区不够

减少字体范围或降低字体质量：

- 去掉 CJK Extension A
- `--bpp 4` 改为 `--bpp 2`
- 用 `--symbols` 按歌曲名裁剪

## 参考文档

- [LVGL 中文字体制作与裁剪手册](/Users/wenbin/Projects/esp-idf/lvgl-esp32/docs/lvgl-font-making-guide.md)
- [板级引脚定义](/Users/wenbin/Projects/esp-idf/lvgl-esp32/main/board/board_pins.h)
- [音频播放器](/Users/wenbin/Projects/esp-idf/lvgl-esp32/main/audio/audio_player.c)
- [音频解码器](/Users/wenbin/Projects/esp-idf/lvgl-esp32/main/audio/audio_decoder.c)
- [ST7796S 驱动](/Users/wenbin/Projects/esp-idf/lvgl-esp32/main/display/st7796s.c)
- [XPT2046 触摸](/Users/wenbin/Projects/esp-idf/lvgl-esp32/main/touch/xpt2046.c)
