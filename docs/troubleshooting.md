# 故障排查

先确认固件版本：OLED 启动画面和 UART 日志会打印 `RP2350 CD-RW emulator v1.2.1-explorer.3`。

## 1. 电脑完全看不到设备

现象：`lsusb` 没有 `1209:cd01`，Windows 设备管理器没有新设备。

```bash
lsusb | grep -i 1209
dmesg | tail -30
```

- 换一根**带数据**的 USB 线。
- 确认不是停在 BOOTSEL/UF2 模式：拔掉重插，不按 BOOTSEL。
- 重新烧录 `dist/cdrw_emulator_v1.2.1-explorer.3.uf2`。
- 自定义板要确认 `PICO_BOARD` 与板型一致（默认 `pico2`）。
- 换主机后置 USB 口或带供电 Hub；测量 3V3 是否稳定，SD 初始化电流峰值可能导致复位。

## 2. 能看到 USB 设备，但系统没出现光驱

```bash
lsusb -v -d 1209:cd01 | head -80
lsblk
dmesg | grep -Ei 'sr0|cdrom|scsi|usb-storage'
```

期望：

- `bInterfaceClass 8`（Mass Storage）
- `bInterfaceSubClass 2`
- `bInterfaceProtocol 80`（`0x50`）
- 内核出现 `sr 0:0:0:0` 和 `/dev/sr0`

如果显示为 `/dev/sdX` 或“可移动磁盘”：

- `INQUIRY` 没有返回 PDT=5，说明链接的不是本仓库的 `usb_cdrom.c`。
- 确认 `src/tusb_config.h` 中 `CFG_TUD_MSC` 为 0。
- `sg_inq /dev/sr0` 可查看外设类型。

Windows：

```powershell
Get-CimInstance Win32_CDROMDrive | Format-List *
```

应看到 `RP2350 CD-RW Drive` 之类的光驱条目，而不是 USB 磁盘。

## 3. 光驱出现，但显示“无光盘”

通常是没有选择虚拟光盘：

- OLED 菜单 → 光盘列表，选择 `.ISO` 或 `.CDR`。
- 扫描范围是卡根目录和 `/discs`，扩展名 `.iso`/`.cdr` 不区分大小写。
- 重新选择后主机会收到 Unit Attention / 媒体事件。若系统未刷新：

```bash
sudo eject /dev/sr0
sudo eject -t /dev/sr0
```

或重新插拔 USB。菜单里的 `Eject/Reload` 会重新加载上次的镜像。

## 4. `SD INIT FAIL` / `CARD NOT FAT/exFAT` / 挂载失败

屏幕区分两类错误：

- `SD INIT FAIL`：SPI/SD 卡未完成初始化，查供电、接线、SPI 速度、卡座。
- `CARD NOT FAT/exFAT`：卡已识别，但找不到可挂载的 FAT32/exFAT 分区。

固件每 5 秒自动重试，插卡后不必重启。

- 卡必须是 **FAT32 或 exFAT**；NTFS、ext4 不支持。
- exFAT 只挂载/读写，不在设备上格式化。
- 支持 MBR、GPT 和无分区表的 superfloppy。
- SD 模块必须是 3.3 V 逻辑；蓝色 AMS1117/74LVC125A 模块的供电方式见[接线文档](wiring.md)。
- 杜邦线过长/接触不良会导致初始化失败；默认已降到 12 MHz，不要盲目提高。
- 换卡、清洁触点，确认 SD 模块 `CS` 接 GP5。

## 5. OLED 不亮

- 模块必须是 **SSD1306**，SH1106 需要改初始化。
- 地址通常 `0x3C`，少数 `0x3D`；修改 `src/board.h` 的 `CDRW_OLED_ADDR`。
- SDA=GP6，SCL=GP7，VCC=3V3，GND 共地。
- 模块一般自带上拉；裸屏需要 4.7 kΩ 上拉到 3.3 V。
- OLED 缺失不影响 USB 光驱功能。

## 6. 编码器不灵 / 方向反 / 按一次跳两格

- A/B 对调可反转方向。
- 一次跳两格：修改 `src/encoder.c` 的 `CDRW_ENCODER_TRANSITIONS_PER_DETENT`（默认 4，部分编码器为 2）。
- 按键接 GP10 与 GND，使用内部上拉。
- 旋转无反应时检查 A/B 是否接 GP8/GP9、公共端是否接 GND。

## 7. 刻录软件找不到可写光驱

- 当前必须是 `.CDR` 可写镜像；`.ISO` 是只读 CD-ROM。
- OLED 显示 `CD-RW` 与 `BLANK`/`READY` 才可写。
- Windows 资源管理器、ImgBurn、BurnAware、CDBurnerXP 均可；Linux 用 `wodim --devices` 和 `dev=/dev/sr0`。
- 若刚格式化过，等待向导完成、设备报告就绪后再操作。

## 8. 刻录开始后失败 / Buffer Underrun / 写入错误

- 速度固定 4×；USB 1.1 带宽不支持 8× 数据 CD。
- 数据刻录用 TAO 或数据 SAO；不支持音频轨、RAW 写和 Form 2。
- SD 卡至少留出约 720 MiB 空闲（700 MiB 镜像 + 元数据 + FAT）。
- 用 `tools/cdrw.py create` 预分配镜像，不要手工造一个随机大小的文件当光盘。
- 换卡排除坏块/降速卡；失败过的盘先执行擦除或重新格式化。
- 刻录时不要拔卡、重启或操作编码器新建盘。

## 9. Windows：资源管理器提示“无法完成格式化”或长时间无响应

- Live File System 格式化是固定包格式化，固件需要清理镜像首尾并写入元数据；USB 1.1 下需要数秒到数十秒。
- 实测从 `FORMAT UNIT` 到首笔 UDF 写入约 9.8 秒（含 Windows 轮询）。
- 若长时间无进展，检查 UART 是否有 `media: format ...` 或 `media: failed to clear/sync image edges`。
- 格式化/擦除失败或中途断电后，盘面进入需要重新初始化的状态（`FORMAT ERR`），重新执行格式化/擦除即可恢复；数据会丢失。

## 10. Windows：已刻录盘显示“0 字节可用”

这是 Windows 对 CD 卷的预期行为，不是故障：`GetDiskFreeSpaceEx` 对 CD 返回 0，可追加空间以 IMAPI/烧录软件显示为准。Mastered 盘仍可继续追加会话；Live File System 盘可直接写入。

## 11. Windows：追加会话后旧文件看不到

- 确认关闭会话后设备被重新枚举（弹出/重新装盘），主机才会重新读取格式 1 TOC。
- 用 `tools/cdrw.py info` 检查会话表：每个会话一条轨，起点递增。
- 旧固件写的 v1/v2 单轨盘可以被当前固件续刻；反向（v3/v4 盘回旧固件）不兼容。

## 12. 镜像状态不对 / 想确认盘面

```bash
python3 tools/cdrw.py info /path/disc.cdr
```

会显示 capacity、data_lba、NWA、会话起点与格式。必要时：

```bash
# 标记为空白（不擦除数据，设备读取返回 0）
python3 tools/cdrw.py blank /path/disc.cdr
```

不要在不了解状态时删除 `.meta`：盘面中可能残留旧数据，固件会按内容重新推断。

## 13. Linux 权限

刻录需要 root 或相应组权限：

```bash
sudo wodim -v dev=/dev/sr0 speed=4 -data image.iso
```

或把用户加入 `cdrom` 组后重新登录。

## 14. 新建空白盘时 USB 断开

`New blank` 需要 `f_expand` 分配 700 MiB，会阻塞主循环数秒，主机可能超时重置。建议：

- 新建/擦除时不要同时进行刻录或挂载；
- 若主机重置了 USB，等待重新枚举，镜像通常已创建；
- 也可以先用 `tools/cdrw.py create` 在 PC 上创建，再在设备菜单选盘。

## 15. 需要提交问题时有用的信息

```bash
lsusb -v -d 1209:cd01
dmesg | tail -100
sudo sg_inq /dev/sr0
udevadm info -q all -n /dev/sr0
```

以及：OLED 当前显示、SD 卡文件系统、刻录软件与版本、UART 日志（115200 8N1，GP0 TX / GP1 RX）。
