# LVGL 中文字体制作与裁剪手册

本文记录当前工程中 LVGL 中文字体的制作流程，方便后续手动生成、替换和裁剪字库。

当前工程已验证的字体文件：

- 生成字体：`main/ui/fonts/lv_font_source_han_sans_sc_14_full.c`
- 原始字体：`managed_components/lvgl__lvgl/scripts/built_in_font/SourceHanSansSC-Normal.otf`
- 应用位置：播放器歌曲名 label
- 当前覆盖范围：ASCII、中文标点、基本 CJK 汉字、全角字符

## 1. 基本原理

LVGL 不能直接使用 `.ttf` / `.otf` 文件。需要先用 `lv_font_conv` 把字体转换成 LVGL 可编译的 `.c` 文件，然后：

1. 把生成的 `.c` 文件加入 `main/CMakeLists.txt`
2. 在使用处用 `LV_FONT_DECLARE(font_name)` 声明字体
3. 通过 `lv_obj_set_style_text_font(obj, &font_name, LV_PART_MAIN)` 应用字体

当前工程只把中文字体用于歌曲名，其它英文 UI 仍使用 `lv_font_montserrat_14`，这样可以避免完整中文字库的行高影响整个界面布局。

## 2. 工具准备

需要 Node.js 和 `lv_font_conv`。

临时使用：

```bash
npx lv_font_conv --version
```

如果希望长期本地安装：

```bash
npm install -g lv_font_conv
lv_font_conv --version
```

如果 `npx` 因网络失败，先确认 npm registry 或代理配置。当前项目生成字体时使用的是 `lv_font_conv 1.5.3`。

## 3. 当前工程推荐命令

在工程根目录执行：

```bash
npx lv_font_conv \
  --bpp 2 \
  --size 14 \
  --font managed_components/lvgl__lvgl/scripts/built_in_font/SourceHanSansSC-Normal.otf \
  -r 0x20-0x7F,0x3000-0x303F,0x4E00-0x9FFF,0xFF00-0xFFEF \
  --format lvgl \
  -o main/ui/fonts/lv_font_source_han_sans_sc_14_full.c \
  --force-fast-kern-format
```

生成后检查文件开头 include。如果生成器写成：

```c
#include "lvgl/lvgl.h"
```

在本工程中需要改成：

```c
#include "lvgl.h"
```

## 4. 参数说明

`--size 14`

字体像素大小。当前播放器 UI 用 14px。字号越大，字库体积越大，渲染开销也越大。

`--bpp 2`

每像素位数。常见选择：

- `--bpp 1`：体积最小，边缘锯齿明显
- `--bpp 2`：推荐，体积和观感平衡
- `--bpp 4`：更平滑，体积明显增加

`-r`

Unicode 范围。裁剪字库最关键的参数，只生成这些字符。

`--format lvgl`

输出 LVGL C 源码格式。

`--force-fast-kern-format`

生成更适合快速查找的 kerning 格式。会略微增大体积，但适合嵌入式运行时使用。

## 5. 常用裁剪范围

### 5.1 只支持英文和数字

```bash
-r 0x20-0x7F
```

适合纯英文 UI。

### 5.2 英文 + 中文标点 + 全角字符

```bash
-r 0x20-0x7F,0x3000-0x303F,0xFF00-0xFFEF
```

不能显示汉字，只显示中英文标点和全角符号。

### 5.3 推荐：基本 CJK 汉字

```bash
-r 0x20-0x7F,0x3000-0x303F,0x4E00-0x9FFF,0xFF00-0xFFEF
```

这是当前工程使用的方案。覆盖绝大多数简体/繁体常用汉字和中文歌名，体积仍能接受。

### 5.4 更完整：加入 CJK Extension A

```bash
-r 0x20-0x7F,0x3000-0x303F,0x3400-0x4DBF,0x4E00-0x9FFF,0xFF00-0xFFEF
```

覆盖更多生僻字。当前测试 14px、bpp2 时生成 `.c` 文件约 11MB，固件约 `0x270c40`，能放入 `0x3F0000` app 分区，但转换和编译更慢。播放器歌名通常不需要这个范围。

### 5.5 最小化：按歌曲名字符集生成

如果只想支持 SD 卡中现有歌曲名，可以把所有歌名用到的汉字整理成一个字符列表，用 `--symbols` 指定。

示例：

```bash
npx lv_font_conv \
  --bpp 2 \
  --size 14 \
  --font managed_components/lvgl__lvgl/scripts/built_in_font/SourceHanSansSC-Normal.otf \
  -r 0x20-0x7F,0x3000-0x303F,0xFF00-0xFFEF \
  --symbols "周杰伦七里香晴天夜曲王菲红豆陈奕迅富士山下" \
  --format lvgl \
  -o main/ui/fonts/lv_font_music_names_14.c \
  --force-fast-kern-format
```

这是体积最小的中文方案，但后续新增歌曲如果包含未收录的字，会显示方块或占位符。

## 6. 接入工程

### 6.1 添加源文件

在 `main/CMakeLists.txt` 的 `SRCS` 中加入：

```cmake
"ui/fonts/lv_font_source_han_sans_sc_14_full.c"
```

在 `INCLUDE_DIRS` 中加入：

```cmake
"ui/fonts"
```

### 6.2 声明和使用字体

示例：

```c
#ifndef LV_FONT_SOURCE_HAN_SANS_SC_14_FULL
#define LV_FONT_SOURCE_HAN_SANS_SC_14_FULL 1
#endif

#if LV_FONT_SOURCE_HAN_SANS_SC_14_FULL
LV_FONT_DECLARE(lv_font_source_han_sans_sc_14_full);
#define UI_CJK_FONT (&lv_font_source_han_sans_sc_14_full)
#else
#define UI_CJK_FONT (&lv_font_montserrat_14)
#endif
```

应用到 label：

```c
lv_obj_set_style_text_font(label, UI_CJK_FONT, LV_PART_MAIN);
```

当前工程中只有 `s_track_label` 使用 `UI_CJK_FONT`。

## 7. sdkconfig 配置

大字库通常需要打开：

```ini
CONFIG_LV_FONT_FMT_TXT_LARGE=y
CONFIG_LV_USE_FONT_COMPRESSED=y
```

如果字体文件末尾报错：

```c
#error "Too large font or glyphs ... Enable LV_FONT_FMT_TXT_LARGE"
```

说明没有启用 `CONFIG_LV_FONT_FMT_TXT_LARGE`。

如果链接或运行时涉及压缩字体，确认启用：

```ini
CONFIG_LV_USE_FONT_COMPRESSED=y
```

## 8. 中文文件名配置

字体只解决“能不能画出来”。中文歌曲名还需要 FATFS 返回 UTF-8 文件名。

当前工程在 `sdkconfig.defaults` 中使用：

```ini
CONFIG_FATFS_LFN_HEAP=y
CONFIG_FATFS_MAX_LFN=255
# CONFIG_FATFS_CODEPAGE_437 is not set
CONFIG_FATFS_CODEPAGE_936=y
CONFIG_FATFS_CODEPAGE=936
# CONFIG_FATFS_API_ENCODING_ANSI_OEM is not set
CONFIG_FATFS_API_ENCODING_UTF_8=y
```

如果这些配置不生效，中文文件名可能扫描不到，或者显示成乱码。

## 9. 体积评估

生成字体后先看 C 文件大小：

```bash
ls -lh main/ui/fonts/lv_font_source_han_sans_sc_14_full.c
```

构建后看 app bin 大小：

```bash
idf.py build
```

构建日志会出现类似：

```text
lvgl-esp32.bin binary size 0x20bca0 bytes.
Smallest app partition is 0x3f0000 bytes.
0x1e4360 bytes (48%) free.
```

当前分区表：

```csv
# Name,   Type, SubType, Offset,  Size, Flags
nvs,data,nvs,0x9000,0x6000,
phy_init,data,phy,0xF000,0x1000,
factory,app,factory,0x10000,0x3F0000,
```

## 10. 字库裁剪建议

优先级建议：

1. 普通中文歌名：使用 `0x4E00-0x9FFF`
2. 有少量特殊字：继续用基本 CJK，额外用 `--symbols` 补字
3. 有大量生僻字：加入 `0x3400-0x4DBF`
4. 固件空间紧张：用 `--symbols` 按歌名生成

示例：基本 CJK + 额外生僻字

```bash
npx lv_font_conv \
  --bpp 2 \
  --size 14 \
  --font managed_components/lvgl__lvgl/scripts/built_in_font/SourceHanSansSC-Normal.otf \
  -r 0x20-0x7F,0x3000-0x303F,0x4E00-0x9FFF,0xFF00-0xFFEF \
  --symbols "龘麤靐䶮" \
  --format lvgl \
  -o main/ui/fonts/lv_font_source_han_sans_sc_14_full.c \
  --force-fast-kern-format
```

## 11. 常见问题

### 11.1 中文显示方块

可能原因：

- 字体范围没有包含该汉字
- label 没有使用中文字体
- 文件名不是 UTF-8

处理：

- 把缺失的字加入 `--symbols`
- 确认 `LV_FONT_DECLARE()` 的字体和 `lv_obj_set_style_text_font()` 使用一致
- 确认 FATFS UTF-8 配置

### 11.2 编译失败：找不到 `lvgl/lvgl.h`

生成文件中的 include 不适合当前 ESP-IDF 组件 include 路径。

改成：

```c
#include "lvgl.h"
```

### 11.3 app 分区不够

减少范围或降低质量：

- `--bpp 4` 改成 `--bpp 2`
- 去掉 `0x3400-0x4DBF`
- 用 `--symbols` 按歌曲名裁剪
- 继续保持 14px，不要轻易升到 16px 或 20px

### 11.4 字体行高变大

Source Han Sans 的全局 font metrics 可能让 `.line_height` 大于字号，例如 14px 字体生成后 line height 可能是 27。当前工程只把中文字体用于歌曲名，避免影响整个 UI。

不要直接手动压低 `.line_height`，否则部分字形可能被裁切。

## 12. 推荐维护流程

1. 确定要覆盖的字符范围
2. 运行 `lv_font_conv` 生成 `.c`
3. 修正 include 为 `#include "lvgl.h"`
4. 确认 `main/CMakeLists.txt` 已包含字体源文件
5. 确认 `sdkconfig.defaults` 有 `CONFIG_LV_FONT_FMT_TXT_LARGE=y` 和 `CONFIG_LV_USE_FONT_COMPRESSED=y`
6. 执行 `idf.py build`
7. 看 bin 大小和分区剩余空间
8. 烧录验证实际中文歌名显示
