# TODO — RP2350 USB CD-RW emulator

当前发布：**v1.2.1-explorer.3**。已完成与未覆盖的验证状态见 `docs/verification.md`，后续方向见 `docs/roadmap.md`。

## P1 — 收尾验证

- [ ] 在 explorer.3 上重跑 ImgBurn 刻录 + Verify。
- [ ] 在 explorer.3 上重跑 Linux `cdrecord` / Kylin 读写。
- [ ] OLED/EC11 逐项复核：选盘、New blank、Erase、Eject/Reload、Info、SCSI debug。
- [ ] Live File System 中删除、重命名文件；同时写入多个大文件。
- [ ] 三个及以上 Mastered 会话的链式追加，重插后逐会话回读。
- [ ] macOS 主机基础读写。
- [ ] 与真实 USB CD-RW 的成功流程抓包逐命令对照。

## P2 — 功能

- [ ] 非标准容量预设（650/800/900 MB）：CAPACITY、FORMAT CAPACITIES、TOC、ATIP 联动，标记 experimental。
- [ ] 第二 LUN 只读工具光盘：多 LUN 的 GET MAX LUN、CBW LUN 字段、独立介质状态。
- [ ] 性能：读三缓冲、CMD25 等待优化、连续镜像的簇映射；以真实卡验证稳定性。

## P3 — 工程

- [ ] GitHub Actions：host 回归 + 交叉编译。
- [ ] 发布自动化：构建、`dist/SHA256SUMS`、Release 附件、版本标签。
- [ ] 真实 SD 卡上的格式化中断/掉电恢复测试。
- [ ] 保持 `README`、`AGENT.MD`、`docs/verification.md` 与本文件随发布同步。

## 非目标

- DVD/BD、USB 2.0/3.0、FunctionFS（见姊妹项目）。
- 音频 CD、CD-Text、RAW 写、MRW/DVD+RW 后台格式化。
- RP2350 上的 24×/52×。
