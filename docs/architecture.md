# 架构与协议

![数据通路](dataflow.svg)

## 总览

```
主机（Windows / Linux）
   │  USB 1.1 Full-Speed，Bulk-Only Transport
   ▼
TinyUSB device stack
   │  CBW → Data → CSW
   ▼
src/usb_cdrom.c  自写光驱类驱动（PDT=5）
   │  SCSI CDB 与数据阶段
   ▼
src/scsi.c       MMC 命令子集、sense、能力/状态
   │
   ▼
src/media.c      光盘状态机、会话、格式化、扇区读写
   │
   ├── .ISO：只读，直接映射文件
   └── .CDR：可写，2048 B/扇区 + .meta sidecar
   │
   ▼
FatFs R0.15 → src/sd_spi.c → microSD（SPI，DMA）
```

主循环里三者协作，没有 RTOS：

```c
for (;;) {
    tud_task();    // USB 事件与 BOT 回调
    scsi_task();   // 推进 IMMED 格式化/擦除的一小步 SD 写入
    ui_task();     // 编码器、OLED、菜单
}
```

格式化/擦除被拆成小块（每次最多写一个 4 KiB 块），因此 USB 轮询不会被长时间阻塞。新建 700 MiB 镜像仍是一次性的 `f_expand` 操作，期间界面会停顿。

## 为什么必须自写 BOT 类驱动

TinyUSB 自带的 `msc_device` 固定返回 `INQUIRY` PDT=0，只提供 `read10/write10` 回调，Windows 会按可移动磁盘加载驱动。本项目在 `usb_cdrom.c` 中注册 application class driver：

- 描述符仍是 Mass Storage / SCSI / BOT
- `INQUIRY` 返回 `Peripheral Device Type = 0x05`
- 自行实现 CBW 解析、IN/OUT 数据阶段、CSW、Bulk-Only Reset、Clear Halt
- 读路径双缓冲预取；写路径一边接收一边写 SD

### BOT 关键行为

- **成功但提前结束的 IN**：若有效字节正好填满 64 字节包且不足 CBW 声明长度，先发零长度包，再发 CSW，避免 CSW 被主机当作数据。
- **失败的 IN**：先 STALL Bulk-IN，待主机 `CLEAR_HALT` 后发送 failed CSW；residue 为未传字节数。
- **失败的 OUT**：继续排空主机已排队的数据，再返回 CSW；residue 按已处理字节计算。
- **Bulk-Only Reset**：保留端点 halt/toggle，按主机清除 IN、OUT 的次序恢复 CBW。
- **短响应**：所有 IN 命令按 CDB 分配长度和内部缓冲上限截断；头部声明的是完整响应长度。

USB 描述符：

| 字段 | 值 |
|---|---|
| `bcdUSB` | `0x0110`（USB 1.1） |
| 设备类 | 0（类在接口上） |
| 接口类/子类/协议 | `08h / 02h / 50h` |
| 端点 | Bulk OUT `0x01`，Bulk IN `0x81`，64 字节 |
| 供电 | 总线供电，250 mA |
| VID:PID | `1209:CD01`（pid.codes 测试空间；量产请替换） |

修改 VID/PID 时同时更新 `src/usb_descriptors.c` 与本文档；Windows 按 VID/PID 缓存设备信息。

## SCSI / MMC 命令子集

响应字段均为 big-endian。

| 命令 | 操作码 | 说明 |
|---|---|---|
| TEST UNIT READY | `00h` | 介质就绪；格式化/擦除中返回 `2/04/04`、`2/04/07` |
| REQUEST SENSE | `03h` | 固定格式 sense；格式化中带进度指示 |
| FORMAT UNIT | `04h` | 无参数或 CD-RW 完整格式化参数表；支持 IMMED |
| INQUIRY | `12h` | PDT=5，VPD 00/80/83 |
| MODE SELECT(6/10) | `15h/55h` | 写参数页 05h、校验页合法性 |
| MODE SENSE(6/10) | `1Ah/5Ah` | 页 01/05/08/0D/2A/30/3F |
| START STOP UNIT | `1Bh` | 虚拟弹出/装载，产生媒体变更 |
| PREVENT ALLOW | `1Eh` | 媒体锁 |
| READ FORMAT CAPACITIES | `23h` | 当前容量 + 00h/10h 可格式化容量 |
| READ CAPACITY(10) | `25h` | 可读末 LBA 与 2048 B 块长 |
| READ(10/12) | `28h/A8h` | 用户数据；支持顺序会话与虚拟 lead-in/out |
| WRITE(10/12) | `2Ah/AAh` | 刻录写入；校验轨型与对齐 |
| VERIFY(10/12) | `2Fh/AFh` | 成功（数据由固件落盘） |
| SYNCHRONIZE CACHE | `35h` | `f_sync` + sidecar |
| READ BUFFER / CAPACITY | `3Ch/5Ch` | 兼容查询 |
| READ TOC/PMA/ATIP | `43h` | 格式 0/1/2/3/4 |
| READ HEADER | `44h` | LBA 的 MSF 与轨型 |
| GET CONFIGURATION | `46h` | Profile/Feature，RT=0/1/2 |
| GET EVENT STATUS | `4Ah` | 媒体/设备忙/特性变更事件 |
| READ DISC INFORMATION | `51h` | 盘状态、会话数、末会话 |
| READ TRACK INFORMATION | `52h` | NWA、Free Blocks、轨型 |
| RESERVE TRACK | `53h` | TAO 预留一个会话 |
| SEND OPC | `54h` | 接受 |
| CLOSE TRACK/SESSION | `5Bh` | 关闭/终结会话 |
| SEND CUE SHEET | `5Dh` | SAO 数据轨 cue 校验 |
| BLANK | `A1h` | 快速擦除，支持 IMMED |
| REPORT KEY | `A4h` | AACS/CPRM 兼容响应 |
| SET READ AHEAD | `A7h` | 接受 |
| GET PERFORMANCE | `ACh` | 读/写 4× 性能描述符 |
| READ DISC STRUCTURE | `ADh` | 拒绝（无 DVD/BD 结构） |
| SET STREAMING | `B6h` | 记录读写速度请求 |
| SET CD SPEED | `BBh` | 选择 4× |
| MECHANISM STATUS | `BDh` | CD-ROM 托盘 |
| READ CD | `BEh` | 拒绝（只支持 READ(10/12) 用户数据） |

不支持的命令返回 `CHECK CONDITION / ILLEGAL REQUEST / INVALID COMMAND`。

### GET CONFIGURATION 特性

- `0000h` Profile List：`000Ah` CD-RW、`0008h` CD-ROM
- `0001h` Core、`0002h` Morphing、`0003h` Removable Medium、`0004h` Write Protect
- `0010h` Random Readable（2048 B，固定包时 blocking=32）
- `001Dh` Multi-Read、`001Eh` CD Read
- `0021h` Incremental Streaming：支持数据块类型 `08h`（Mode 1 / 2048）、`0Ah`（XA Form 1 / 2048）、`0Bh`（XA Form 1 / 2056）
- `0023h` Formattable、`0026h` Restricted Overwrite（仅固定包盘）
- `002Dh` CD Track At Once、`002Eh` CD Mastering（SAO + CD-RW）

按 RT=0/1/2 返回“全部支持”、“当前有效”、“指定特性”，并按介质状态设置 Current 位；短查询只返回请求长度，头部仍声明完整长度。

### 盘面状态

**Disc Information** 随会话状态变化：

- 空盘：`Disc Status=0`、`State of Last Session=0`，36 字节，带 ATIP lead-in/out。
- 可追加（已关闭会话、下一会话为空）：`Disc Status=1`、`State of Last Session=0`；会话数包含下一空会话。
- 会话写入中：`State of Last Session=1`。
- 已终结：`Disc Status=2`、`State of Last Session=3`。
- 固定包格式化盘：单会话、`Complete`。

**READ TOC**：

- 格式 0：返回格式 1 起的所有已关闭会话轨道，最后一条是 `AAh` lead-out。
- 格式 1：最后已关闭会话的首轨与起始 LBA（IMAPI 用它定位可导入会话）。
- 格式 2：Full TOC，含 A0/A1/A2、各会话已录轨、以及可追加时的 B0 和首个 lead-in 的 C0。
- 格式 4：ATIP（CD-RW、1×–4× 介质范围、lead-in/lead-out）。
- 数据轨 control 为 `14h`（incremental data），固定包盘为 `15h`。

**READ TRACK INFORMATION**：

- 已关闭轨：`LRA_V=1`、`NWA_V=0`，不报告剩余容量。
- 当前会话轨：`NWA_V=1`，NWA 为最新高水位。
- 下一条 invisible 轨（会话号或轨号 `FFh` 查询）：48 字节，`Blank=1`，报告 NWA 和余量。
- 固定包盘：36 字节，`B1/02`，固定包 32 扇区，`LRA` 为最后写入位置。

完整磁盘容量 358400 扇区（700 MiB），固定包格式化容量 295264 扇区（576.6875 MiB，预留包开销）。空白盘保持 700 MiB 的可写容量显示，固定包盘报告实际格式化容量。

## 写入与轨道

### 写参数页 05h

默认：Track-at-Once、track mode `05h`、数据块类型 `08h`、多会话位 `11b`、包大小 32、Audio Pause 150。`MODE SELECT` 可修改可写字段，读回保持一致；非法组合返回 `05/26/00`。

| 写入方式 | 数据块类型 | 会话格式 | 存储 |
|---|---|---|---|
| Mode 1 | `08h` | `00h` | 2048 B 用户数据 |
| XA Mode 2 Form 1 | `0Ah` | `20h` | 2048 B 用户数据 |
| XA Form 1 + 子头 | `0Bh` | `20h` | 2048 B 用户数据（校验子头） |
| 原始帧 | — | — | 2352/2368/2448：校验 sync/mode 后取偏移 16/24；2056/2332/2336：校验 XA 子头 |

原始 XA Form 1 的正确偏移是 24（sync 12 + header 4 + subheader 8）；Mode 1 为 16。轨道格式逐会话保存，重新装盘后读回一致。音频、Form 2、RAW 写模式被拒绝（`05/26/00` 或 `05/64/00`）。

### 刻录顺序

```
MODE SELECT(05h)        选择 TAO/SAO、多会话、数据块类型
RESERVE TRACK           开始一个会话（可选）
WRITE(10/12)            连续写入 2048 B 用户数据
SYNCHRONIZE CACHE       落盘 + sidecar
CLOSE TRACK/SESSION     关闭（function 2）或终结（function 3）
```

固件不解析 ISO/UDF，只保存用户数据；文件系统是主机写入的内容。连续会话之间使用虚拟 LBA，不人为插入物理间隙。

## 光盘状态机

```
NO_MEDIA
   │ media_load(.iso)                 │ media_load(.cdr)
   ▼                                  ▼
READ_ONLY (complete, wp=1)          BLANK (空盘，0 会话)
                                      │ BLANK/FORMAT UNIT(IMMED)
                                      ▼
                                  FORMATTING / ERASING ──失败──► FORMAT_ERROR
                                      │ 完成（镜像+sidecar 已同步）      │ 重试格式化/擦除
                                      ▼                                ▼
                                  READY / 格式化固定包盘 ◄─────────────┘
                                      │ WRITE（顺序会话）
                                      ▼
                                  INCOMPLETE（会话打开）
                                      │ CLOSE function 2（保持可追加）
                                      ▼
                                  追加盘（末会话关闭、下一会话为空）
                                      │ 再次 WRITE 或 CLOSE function 3
                                      ▼
                                  COMPLETE（终结，只读）
```

- **顺序盘**：每个会话一条数据轨，最多 99 个会话；已关闭轨写保护，只能写入当前会话或新会话。
- **固定包盘**：整盘一个固定包轨，允许 32 扇区对齐的随机改写（Live File System 使用）。
- **格式化/擦除**：清零镜像首尾各最多 1 MiB，更新 sidecar。IMMED 请求立即返回，`scsi_task` 分批推进；期间除 INQUIRY、GET CONFIGURATION、GET EVENT STATUS 外的命令返回 `2/04/04` 或 `2/04/07`，`REQUEST SENSE` 带进度；完成后发送特性变更事件。中途失败或断电后，sidecar 标记 `REINITIALIZE`，重新装盘后拒绝读写并要求重新格式化/擦除。

## `.CDR` 镜像与 sidecar

### 镜像

- 大小 = `capacity_lba × 2048`
- 偏移 = `LBA × 2048`
- 只含用户数据，无 sync/header/EDC/ECC
- 默认 700 MiB = 358400 扇区

设备用 `f_expand` 预分配；主机工具用 `posix_fallocate`，失败时写零。

### `.meta`

`<image>.meta`，little-endian，CRC32 保护：

| 版本 | 大小 | 内容 |
|---|---|---|
| v1 | 48 B | 旧版单轨状态 |
| v2 | 48 B | 空盘/单轨；增加 `FORMATTED`、`REINITIALIZE` 标志 |
| v3 | 56–444 B | 44 B 前缀 + 每会话起始 LBA（LE u32），最多 99 条 |
| v4 | 同 v3 | 起始 LBA 最高位标记该会话为 XA Form 1 |

前缀字段：magic `RPCDRW01`、version、flags、capacity_lba、data_lba、nwa、track_start、reserved[4]、CRC32。

Flags：

```
bit0  BLANK
bit1  COMPLETE
bit2  SESSION_OPEN
bit3  WRITE_PROTECTED
bit4  FORMATTED
bit5  REINITIALIZE（中断的格式化/擦除，需要重新初始化）
```

sidecar 损坏时固件拒绝加载；缺失时按内容推断（ISO9660 PVD、UDF、首扇区非零、全零）。v1/v2/v3 无逐轨格式信息，按 Mode 1 处理。

## 缓冲与吞吐

- USB Bulk 端点 64 字节，FS 帧 1 ms
- 读：两个 32 KiB 缓冲，USB 发送当前块时预读下一块
- 写：两个 32 KiB 缓冲，接收块 B 的同时写 SD 上的块 A
- 原始扇区转换批量 16 扇区
- 4× CD = 600 KiB/s；USB FS 理论 1.5 MB/s，BOT 实际约 1.0–1.2 MB/s
- SD SPI 12 MHz（实际约 10.7 MHz），DMA 搬运数据块
- 实测读 500+ KB/s、写约 400 KB/s

## 参考

- [T10 MMC-4 命令集草案](https://www.cs.rit.edu/usr/local/pub/wrc/doc/hardware/scsi/scsi3/cmdsets/mmc4r01g.pdf)
- [TinyUSB](https://github.com/hathach/tinyusb)
- [FatFs](https://elm-chan.org/fsw/ff/)
- [RP2350 数据手册](https://datasheets.raspberrypi.com/rp2350/rp2350-datasheet.pdf)
