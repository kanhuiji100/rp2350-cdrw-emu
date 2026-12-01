# RP2350 USB CD-RW 光驱模拟器

把一块 **RP2350 / Pico 2** 做成 USB 外置 CD-RW 光驱：主机把它识别为 **SCSI Peripheral Device Type = 5 的光驱**，而不是 U 盘。microSD 卡上的 `.ISO` 作为只读 CD-ROM，`.CDR` 作为可重写 CD-RW，支持 ImgBurn、Windows 资源管理器（Mastered 与 Live File System）、Linux `cdrecord`/Kylin 的刻录、擦除和读取。

**当前发布版本：`v1.2.1-explorer.3`** → [下载固件](dist/cdrw_emulator_v1.2.1-explorer.3.uf2) · [SHA-256](dist/SHA256SUMS)

## 实测状态

| 主机与场景 | 结果 |
|---|---|
| Windows 资源管理器，Mastered 首次刻录、追加、重插读回 | ✅ 实测通过（explorer.2 起） |
| Windows 资源管理器，Live File System 格式化、两轮写入、重插后 SHA-1 核对 | ✅ 实测通过（explorer.3） |
| Windows 资源管理器识别为 CD-RW，BurnAware 显示 4× | ✅ 实测通过 |
| ImgBurn 刻录 + Verify | ✅ 实测通过（v1.1 硬件基线） |
| Linux `cdrecord` / Kylin 刻录和读取 | ✅ 实测通过（v1.1 硬件基线） |

协议、镜像和格式化时序的主机回归见[验证记录](docs/verification.md)。

## 功能

| 功能 | 状态 |
|---|---|
| USB Full-Speed 光驱枚举（PDT=5） | ✅ |
| ISO9660 只读 CD-ROM | ✅ |
| `.CDR` 可重写 CD-RW 镜像，Mode 1 与 XA Mode 2 Form 1 | ✅ |
| Mastered 单会话 / 多会话追加（最多 99 个会话） | ✅ |
| Live File System（固定包写入）格式化与随机改写 | ✅ |
| `BLANK` / 快速擦除 / 格式化（含异步进度） | ✅ |
| RESERVE TRACK / CLOSE / TOC / Disc Info / Track Info | ✅ |
| 4× CLV 速度报告（速度页、性能查询、ATIP 一致） | ✅ |
| OLED 状态页、菜单、光盘浏览 | ✅ |
| EC11 编码器操作 | ✅ |
| MCU 端新建 700 MiB 空白镜像、快速擦除 | ✅ |
| FAT32 / exFAT 挂载，MBR / GPT / superfloppy | ✅ |
| SD SPI DMA、双缓冲读、写路径流水线 | ✅ |

## 硬件

- Raspberry Pi Pico 2 / RP2350A
- microSD SPI 模块 + microSD 卡（FAT32 或 exFAT）
- SSD1306 128×64 I²C OLED（`0x3C`）
- EC11 带按键旋转编码器
- USB 数据线、杜邦线、外壳

| Pico 2 | 外设 | 说明 |
|---|---|---|
| GP2 | microSD **SCK** | SPI0 SCK |
| GP3 | microSD **MOSI** | SPI0 TX |
| GP4 | microSD **MISO** | SPI0 RX |
| GP5 | microSD **CS** | 手动片选 |
| GP6 | OLED SDA | I2C1 |
| GP7 | OLED SCL | I2C1 |
| GP8 | 编码器 A | 内部上拉 |
| GP9 | 编码器 B | 内部上拉 |
| GP10 | 编码器按键 | 内部上拉，按下接 GND |
| 3V3 | OLED / 编码器 VCC | SD 模块的 VCC 按模块类型接 3V3 或 VBUS，见接线文档；信号均为 3.3 V 逻辑 |
| GND | 所有模块 GND | 共地 |
| GP25 | 板载 LED | 状态指示 |

> **GP2–GP5 不能按“CS、SCK、MOSI、MISO”的顺序随意改。** RP2350 的 SPI0 硬件映射固定为 GP2=SCK、GP3=MOSI、GP4=MISO、GP5=CS。接线细节、SD 模块供电和调试串口见[docs/wiring.md](docs/wiring.md)。

## 编译与烧录

依赖（Debian/Ubuntu/LMDE）：

```bash
sudo apt install -y build-essential cmake ninja-build git \
  gcc-arm-none-eabi libnewlib-arm-none-eabi \
  python3 xorriso dosfstools mtools
```

仓库已带 Pico SDK 2.1.1 和 TinyUSB。

```bash
./tools/build.sh
# 生成 build/cdrw_emulator.uf2
# 同时复制并更新 dist/cdrw_emulator_v1.2.1-explorer.3.uf2 与 dist/SHA256SUMS
```

自定义板子：

```bash
cmake -S . -B build -G Ninja -DPICO_BOARD=pico2 \
  -DPICO_SDK_PATH="$PWD/third_party/pico-sdk" -DCDRW_SD_CD=14
cmake --build build
```

烧录：按住 BOOTSEL 插入 Pico 2，出现 `RPI-RP2` 盘后把 UF2 拖入，设备自动重启。也可以用 `./tools/flash.sh`（优先 picotool）。

## SD 卡与光盘

### SD 卡

- FAT32 或 exFAT（exFAT 只挂载/读写，不在设备上格式化）
- 不支持 NTFS
- MBR、GPT 或无分区表的 superfloppy 均可
- 首次启动会在根目录创建 `/discs`

### 新建空白盘（无需 PC）

OLED 菜单 `MENU -> New blank` 创建 `/discs/DISCxx.CDR`，预分配 700 MiB，并清零首尾各 1 MiB。等待提示完成。

### 快速擦除

OLED 菜单 `MENU -> Erase`，或主机的 `BLANK`/格式化命令。只清零首尾各最多 1 MiB 并重置会话状态，不是完整 700 MB 擦除；足以清掉旧的 ISO/UDF 关键结构。

### PC 工具

```bash
# 700 MiB 空白 .CDR + .meta
python3 tools/cdrw.py create /media/$USER/SDCARD/discs/DISC01.CDR --size-mb 700

# 把现有 ISO 导入 .CDR
python3 tools/cdrw.py import ./data.iso /media/$USER/SDCARD/discs/DISC01.CDR --size-mb 700

# 查看状态（会话、轨道、格式、ISO 块数）
python3 tools/cdrw.py info /media/$USER/SDCARD/discs/DISC01.CDR

# 文件夹 -> ISO9660/Joliet
python3 tools/cdrw.py mkiso ./my_files /tmp/my_files.iso --volume-id MYDATA
```

### 镜像格式

- `.CDR`：每扇区 2048 字节用户数据，支持 Mode 1 和 CD-ROM XA Mode 2 Form 1。轨道格式记录在 `.meta` 中。
- `.CDR.meta`：little-endian 状态文件，带 CRC32。
  - v1/v2（48 字节）：空盘或单轨
  - v3：会话表，记录最多 99 条轨的起始 LBA
  - v4：在 v3 基础上用起始 LBA 的最高位标记 XA Form 1
  - 旧格式未标记的轨道按 Mode 1 解释
- `.ISO`：只读 CD-ROM，直接映射文件。

备份或迁移时请**成对复制 `.CDR` 与 `.meta`**。

## 使用

### Linux

设备出现为 `/dev/sr0`：

```bash
dd if=/dev/sr0 of=/tmp/disc.iso bs=2048 count=1000 status=progress
cdrecord -v dev=/dev/sr0 driveropts=burnfree -eject image.iso
```

Kylin 的镜像刻录也可用。

### Windows

资源管理器可以直接使用：双击光驱选择“刻录光盘”。

| 选项 | 用法 |
|---|---|
| 用于 CD/DVD 播放器（Mastered） | 首次写入或追加：把文件拖入“准备好写入到光盘中的文件”，选“完成刻录”。重新装盘后可继续追加。 |
| 类似于 U 盘（Live File System） | 选择该选项完成格式化，之后可直接复制和修改文件。格式化后盘片为 32 扇区固定包，可随机改写；删除/重命名尚未单独实测。 |

补充说明：

- 格式化/擦除会清零镜像首尾各最多 1 MiB。Windows 请求后台执行时，固件分批处理并响应 USB 轮询；镜像与元数据同步完成即报告就绪。实测 `FORMAT UNIT` 到首笔 UDF 写入约 9.8 秒（含 Windows 轮询）。
- 已刻录的 Mastered 卷在资源管理器里可能显示“0 字节可用”，这是 Windows 对 CD 卷的设计行为；追加刻录仍可用。可追加容量以 IMAPI/烧录软件显示的剩余空间为准。
- 若清理时断电或 SD 写入失败，重新装盘后固件会报告介质需要重新初始化，执行一次格式化或擦除即可恢复。

### 菜单

- 转动：选择
- 短按：进入/确认
- 长按：返回
- `Info`：路径、容量、数据末尾、NWA、状态
- `New blank`：新建空白盘
- `Erase`：快速擦除
- `Eject/Reload`：虚拟弹出/加载

## 性能

- USB Full-Speed 12 Mbps
- SD SPI 12 MHz（该卡/模块上 16/20 MHz 不稳定，默认固定 12 MHz）
- SD SPI DMA、双缓冲读、写路径流水线
- 实测约 **读 500+ KB/s、写约 400 KB/s**
- 4× CLV 刻录稳定；更高倍速受 USB 1.1 带宽限制

详见[性能与平台上限](docs/performance.md)。

## 项目结构

```text
.
├── CMakeLists.txt
├── src/
│   ├── main.c              # 主循环、启动、scsi_task
│   ├── usb_cdrom.c         # 自写 BOT 光驱类（PDT=5）
│   ├── usb_descriptors.c   # USB 描述符
│   ├── scsi.c/.h           # MMC/SCSI 子集
│   ├── media.c/.h          # 光盘状态机、扇区读写、格式化、meta
│   ├── media_meta.h        # sidecar 布局
│   ├── storage.c/.h        # FatFs 文件/目录/新建/擦除
│   ├── sd_spi.c/.h         # SPI SD + DMA
│   ├── oled.c/.h           # SSD1306
│   ├── encoder.c/.h        # EC11
│   ├── ui.c/.h             # 菜单/状态页
│   └── font5x7.c/.h
├── third_party/fatfs/      # FatFs R0.15（FAT32 + exFAT）
├── tools/                  # build / flash / 镜像工具
├── tests/                  # SCSI / BOT / 工具 / FatFs 回归
├── docs/
└── dist/                   # 发布固件与校验和
```

## 测试

```bash
./tests/run.sh
```

覆盖：

1. SCSI/MMC 响应：能力查询、TOC、轨道、容量、写参数、事件、格式化时序与进度
2. USB BOT 状态机：失败 IN、短 IN、ZLP、复位恢复
3. `tools/cdrw.py` 元数据与镜像工作流
4. 真实 FatFs 镜像上的格式化、固定包改写、双会话 ISO 回读（genisoimage/xorriso）

## 已知限制

- 只模拟 CD 类介质，不模拟 DVD/BD。
- exFAT 只支持挂载/读写，卡需先在 PC 上格式化。
- 快速擦除是首尾边缘清理，不是全盘擦除。
- 最高 4×；8× 以上受 USB 1.1 带宽限制。
- SD SPI 固定 12 MHz；16/20 MHz 在该卡/模块上不稳定。
- OLED 固定 SSD1306 128×64 I²C `0x3C`；SH1106 需要改初始化。
- 不支持 CD-Text、真实音频轨和 RAW 写。

## 文档

- [架构与协议](docs/architecture.md)
- [接线与硬件](docs/wiring.md)
- [性能与平台上限](docs/performance.md)
- [验证记录](docs/verification.md)
- [故障排查](docs/troubleshooting.md)
- [后续路线](docs/roadmap.md)
- 开发者入口：[AGENT.MD](AGENT.MD) · [TODO.MD](TODO.MD)

## 许可

MIT License。第三方组件：Pico SDK（BSD-3-Clause）、TinyUSB（MIT）、FatFs（FatFs 许可）、5×7 字体（BSD/公共领域）。详见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。

GitHub: <https://github.com/kanhuiji100/rp2350-cdrw-emu>
