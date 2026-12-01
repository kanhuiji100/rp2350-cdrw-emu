# 验证记录

本页记录 **v1.2.1-explorer.3** 的验证状态。历史版本的过程记录见 git 提交历史。

## 结论

| 项目 | 状态 | 依据 |
|---|---|---|
| 主机回归（SCSI / BOT / 镜像工具 / FatFs / 双会话 ISO） | ✅ 全部通过 | `bash tests/run.sh` |
| ASan/UBSan | ✅ 通过 | SCSI、BOT、FatFs 三组 |
| 固件构建 | ✅ 零警告 | Pico SDK 2.1.1，`pico2` Release |
| Windows 资源管理器 Mastered 首次刻录、追加、重插读回 | ✅ 实机通过 | explorer.2 |
| Windows 资源管理器 Live File System 格式化、两轮写入、重插读回 | ✅ 实机通过 | explorer.3，用户核对 SHA-1 |
| BurnAware 显示 4× | ✅ 实机通过 | explorer.3 截图 |
| ImgBurn 刻录 + Verify | ✅ 实机通过（v1.1 基线） | v1.1.0 |
| Linux `cdrecord` / Kylin 刻录与读取 | ✅ 实机通过（v1.1 基线） | v1.1.0 |
| OLED / EC11 全菜单流程 | ⚠️ 待逐项复核 | — |
| Live File System 中删除/重命名单个文件 | ⚠️ 未单独实测 | 固定包随机改写已验证，但未做删除操作 |

## 环境

| 项 | 值 |
|---|---|
| 开发机 | LMDE 7（Debian 13），x86_64 |
| 交叉编译器 | `arm-none-eabi-gcc 14.2.1` |
| CMake / Ninja | 3.31.6 / 1.12.1 |
| Pico SDK | 2.1.1（`third_party/pico-sdk`） |
| TinyUSB | 0.18.0 |
| FatFs | R0.15（FAT32 + exFAT，代码页 936） |
| 目标板 | `pico2`（RP2350A） |
| 主机测试工具 | xorriso、genisoimage、dosfstools、mtools |

## 发布产物

```bash
./tools/build.sh
sha256sum -c dist/SHA256SUMS
```

- `build/cdrw_emulator.uf2`
- `dist/cdrw_emulator_v1.2.1-explorer.3.uf2`
- `dist/SHA256SUMS`

构建输出（gcc Release）：

```text
text 271172  data 0  bss 128740
```

以 `dist/SHA256SUMS` 为准。

## 主机回归覆盖

`tests/run.sh` 依次执行：

1. **SCSI/MMC**（`tests/test_scsi.c`）
   - INQUIRY / VPD、READ CAPACITY、GET CONFIGURATION（RT=0/1/2、短查询、无盘与换盘）
   - Disc Information、TOC 格式 0/1/2/4、Track Information（已关闭轨、当前轨、invisible 轨）
   - 写参数页 05h 的默认值、掩码与回读；非法组合拒绝
   - READ FORMAT CAPACITIES：空盘、顺序盘、固定包盘、只读盘、短分配长度
   - 速度页 2Ah、GET PERFORMANCE（读写、类型 03h）、ATIP、SET CD SPEED
   - FORMAT UNIT / BLANK：IMMED、进度 sense、完成、失败与重试、空盘保护
   - Full TOC 99 会话边界、多会话 lead-out、B0/C0
2. **USB BOT**（`tests/test_usb_bot.c`）
   - 失败 IN 的 STALL → CLEAR_HALT → failed CSW，residue 正确
   - 成功短 IN 的零长度包、CBW/CSW tag 与长度
   - Bulk-Only Reset、重复 Clear Halt、传输中复位
   - 读预取失败、写流水线中途失败、虚拟 lead-in/out 跨块
3. **镜像工具**（`tests/test_tool.py`）
   - v1/v2/v3/v4 sidecar 读写与 CRC
   - 多会话表、99 轨、XA 标记、损坏 sidecar 拒绝
   - 空白/导入/ISO 生成
4. **真实 FatFs**（`tests/fatfs_smoke.c`）
   - MBR/FAT32 镜像上的新建、格式化、固定包写入、随机改写、同步、重载
   - 同步失败注入 → 重新装盘 → 报错与重试恢复
   - 双会话 ISO 回读：genisoimage 与 xorriso 各生成第二会话，重新挂载后从格式 1 TOC 定位会话 2，新旧文件均与源文件逐字节一致
   - XA 单轨、99 条交替轨、原始帧偏移、错误帧拒绝

## Windows 实机验证

### explorer.1 · 识别与首次 Mastered 刻录

- 空白 700 MiB `.CDR` 在资源管理器中显示可用容量，双击打开“刻录光盘”。
- 首次 Mastered 刻录完成，弹出并重新装盘后可读取文件。
- 设备被识别为 CD-RW，BurnAware 显示 4×。

### explorer.2 · Mastered 追加

- 在已刻一次的盘上追加第二个会话：23 笔 `WRITE(10)` 连续写入 LBA 726–1429，共 704 × 2048 字节，全部成功。
- 关闭会话后重插：格式 1 TOC 指向会话 2，新文件 `config.cfg`（6739 字节）位于会话 2，旧 PNG 仍引用第一会话原位置。
- 抓包（SHA-256 `8c1b5bc6…`）：2352 笔 BOT 命令全部闭合，无 BOT 阶段错误；99 笔失败均为探测/无盘等待。
- 追加前的抓包解释了资源管理器“612 KB 已用”的来源：第一会话 ISO9660/Joliet 卷长度恰为 306 × 2048 字节。

### explorer.3 · Live File System

Windows 资源管理器在空白盘上完成“类似于 U 盘”格式化，随后两轮写入文件，每轮安全弹出并重新装盘，测试者计算的文件 SHA-1 均与源文件一致。BurnAware 显示 4×。

USBPcap 样本 SHA-256 `a852b6a3…`，184.45 秒、10,964 帧、1,988 笔 BOT 命令：

| 阶段 | 帧号 | 结果 |
|---|---|---|
| 快速擦除 | 3501 → 3606 | 14.789 s 发出 `BLANK`，22.878 s 首次就绪，8.09 s |
| 固定包格式化 | 3625 → 3786 | 22.910 s 发 `FORMAT UNIT`（295264 块、32 块/包、IMMED），30.613 s 首次就绪，7.70 s |
| UDF 初始化 | 3874、4007 | 轨 1 `B1/02`，包大小 32；32.687 s 首笔 `WRITE(10)`，距 FORMAT 9.78 s |
| 首轮写入/读回 | 6845–6863、8500–8590 | 文件 140020 字节；重插后可比 139,964 字节全部一致 |
| 追加/读回 | 8949–8991、10686–10844 | 文件 424448 字节；重插后可比 424,280 字节全部一致 |

- 全部 28 笔 `WRITE(10)` 均为 32 扇区对齐、64 KiB，成功且 residue 0。
- UDF 2.01、可覆写分区；LVID 在两轮写入中原地更新，文件计数 0 → 1 → 2。
- 两次重新枚举后仍为同一固定包轨（295264 × 2048 字节 = 576.6875 MiB）。
- 抓包对 64 KiB 单帧截断 28 字节，完整 SHA-1 由 Windows 侧计算；表中是抓包两端都可见的字节。

## 历史基线

v1.1.0 在 RP2350 实物上验证了 USB 光驱枚举、SD 卡读写、ImgBurn 刻录/Verify、Linux/Kylin + cdrecord。这些路径在协议层由当前主机回归继续覆盖，但未在 explorer.3 上重新上板复测。

## 尚未覆盖

- OLED/EC11 的每条菜单路径（新建、擦除、选盘、弹出/加载）逐项上板复核。
- Live File System 中删除、重命名文件，以及同时写入多个大文件。
- 超过两个会话的 Mastered 链式追加。
- macOS 主机。
- 真实 USB 高速平台上的 24×/52×（RP2350 的 USB 1.1 不支持）。
