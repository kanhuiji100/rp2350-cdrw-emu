# 后续路线

当前发布：**v1.2.1-explorer.3**。Windows 资源管理器的 Mastered 与 Live File System 两条刻录路径均已在实机打通，Linux/ImgBurn 路径来自 v1.1 基线。详见[验证记录](verification.md)。

## 已完成（不再作为开发目标）

- Windows 资源管理器识别为 CD-RW、显示 4×
- Mastered 首次刻录、追加会话、重插读回
- Live File System 格式化、固定包随机改写、两轮写入及重插校验
- 格式化完成事件与真实进度（去掉固定等待）
- XA Mode 2 Form 1 轨道、速度页/性能查询/ATIP 一致性、格式容量语义
- 多会话（每会话一条数据轨，最多 99 轨迹）持久化

## P1 — 收尾验证

1. 在 explorer.3 上重跑 ImgBurn 刻录 + Verify，以及 Linux `cdrecord`/Kylin 读写。
2. OLED/EC11 全菜单路径逐项上板复核：选盘、New blank、Erase、Eject/Reload、Info。
3. Live File System 中删除、重命名文件；同时写入多个大文件。
4. 三个及以上 Mastered 会话的链式追加。
5. 与真实 USB CD-RW 的成功流程抓包逐命令对照（当前只对照了真实空盘，见历史抓包报告）。
6. macOS 主机的基础读写验证。

## P2 — 功能增强

### 非标准容量

容量由 `READ CAPACITY`、`READ FORMAT CAPACITIES`、TOC lead-out、Disc/Track Information 和 ATIP 共同决定。可以在保持一致的前提下提供 650/800/900 MB 预设：

- 镜像文件大小决定 `capacity_lba`；当前工具固定 700 MiB。
- ATIP lead-out 与格式化容量需要随预设联动。
- 非标准容量在 Windows/ImgBurn 上可能触发警告，标记为 experimental。

### 第二 LUN 工具光盘

给设备增加一个只读工具光盘 LUN：

- 固件内置一个 ISO9660 工具盘（`cdrw.py`、使用说明、版本信息）。
- 没有选择镜像时作为 LUN0；选择镜像后作为 LUN1。
- 需要在 `usb_cdrom.c` 中处理多 LUN 的 `GET MAX LUN`、CBW 里的 LUN 字段和每 LUN 独立介质状态。

收益：在没有网络/没有 SD 卡工具的情况下，也能从光盘直接取得镜像工具。

### 性能与平台

RP2350 的 USB Full-Speed 和 12 MHz SD SPI 决定了 4× 是稳定上限。进一步优化（第三缓冲、更高 SD 时钟、SPI 4-bit SD）的收益与风险见[性能与平台上限](performance.md)。24×/52× 必须换 USB High-Speed 平台（STM32H7 + ULPI、Linux SBC + FunctionFS 等），不属于本项目的维护范围。

## P3 — 工程质量

- 持续集成：在 host 上跑 `tests/run.sh` 和固件构建，覆盖交叉编译。
- 发布流程：`tools/build.sh` 已更新 `dist/SHA256SUMS`；可加 GitHub Release 附件与版本标签。
- 恢复/断电测试：在真实 SD 卡上验证格式化中断、掉电后的重新初始化路径。
- 文档：每次发布同步更新 `README`、`AGENT.MD`、`TODO.MD` 与本页。

## 非目标

- DVD/BD 介质与 USB 2.0/3.0 传输：由姊妹项目 `pi3b-cdrw-emu` 承担。
- 音频 CD、CD-Text、RAW 写、MRW/DVD+RW 后台格式化。
- 在 RP2350 上追求 24×/52×。
