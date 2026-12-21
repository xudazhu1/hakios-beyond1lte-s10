# UFS 偶发读超时导致 UI 冻结（S10 / Exynos 9820）

状态：**已确认日志证据，待独立修复**（2026-12-22 记录；不属于背光/CoreBrightness 改动）。

## 现象

设备偶发 UI 冻结，随后大量系统进程崩溃、SpringBoard/backboardd 重启（桌面转圈后恢复）。首次注意于 `gl884`（`logs/usb-console-gl884.txt`，文档恢复后保留在 `docs/CELLULAR-VOLTE-S10.zh.md` 的 gl884 记录），在 `gl942`、`gl976` 的实抓中再次出现。

## 日志证据

### `gl976`（`logs/usb-console-gl976.txt`，COM8 02:09:36 打开，抓 60 s）

- line 9997：
  `ufs: native: slot 2 (read LUN 0, blocks 3427171..3427179) not done in 10 s (doorbell 00000000, IS 00000000, HCS 0000010f): this path is off from now on`
- line 9998：
  `ufs: native: slot 2 stuck: its descriptor 14000000 00000000 00000000 00000000 e8005900 00000000 04000400 08000090 (OCS 0: WRITTEN BACK); response 21 00 00 02 00 00 00 00; UTRLCNR 00000004, UTRLRSR 00000001, task doorbell 00000000, in flight 1`
- line 10000-10001：
  `ufs: native: the path is turned off (from 0xfffffff0075eaa10)`
  `ufs: native: reads off now (usable 1, in 1, dead 1, closed 0)`
- 随后 3 秒内出现 64 条 `exited due to SIGBUS`（`mobileactivationd`、`parsecd`、`cloudd`、`FileProvider`、`locationd`、`nanoregistryd` 等），784 条 SQLite `disk I/O error`（`knowledgeC.db`、`RMAdminStore-Local.sqlite` 等）。
- line 10401：`SpringBoard [9] exited due to SIGBUS`；line 14555：`backboardd [20] exited due to SIGBUS`；随后 launchd 重新拉起 `SpringBoard [230]`、`backboardd [260]`（line 14904 等）。
- 没有内核 panic；这是 UFS 读路径关闭后的用户态 `SIGBUS` 风暴与服务重启链。

### 历史复现

- `logs/usb-console-gl942.txt` line 9528：`ufs: native: slot 2 (read LUN 0, blocks 2052988..2052991) not done in 10 s ... this path is off from now on`，同文件 141 条 `exited due to SIGBUS`、745 条 `disk I/O error`。
- `logs/usb-console-gl884.txt`（记录见 `CELLULAR-VOLTE-S10.zh.md` gl884/gl909 注）：`slot 2 (read LUN 0, blocks 3429541..3429549) not done in 10 s`，70+ 条 SIGBUS。
- 故障请求均为 `slot 2` 的 LUN 0 读，`doorbell 00000000, IS 00000000`，超时 10 s 后驱动主动关闭读路径。

## 驱动路径

- `drivers/storage/ufs/hakios.ufshc.c`：`hc_wait()`（约 1370-1390 行）`TIMEOUT_MS 10000`，超时打印 `not done in %u s ... this path is off from now on` 并调用 `hc_off()`（约 1178-1196 行）置 `hc_dead = true`、打印 `the path is turned off`；
- `hc_rw()`（约 1712-1720 行）在 `hc_dead` 后对读返回 `ENXIO` 并打印 `reads off now`；
- 此后所有文件页回读/元数据读失败；已映射文件访问缺页失败会向进程投递 `SIGBUS`，SQLite 收到 `disk I/O error`，`SpringBoard`/`backboardd` 也会因读盘失败退出。

## 待处理工作项（以后处理）

1. 查清为何偶发命令永远不完成：`HCS 0000010f` 下 `doorbell 0`、`IS 0` 是控制器/DMA 无响应、中断丢失、还是 UFS 设备链路进入异常；对比原厂 UFS 错误恢复流程。
2. 超时不应立即永久关闭所有读：考虑对被卡住的 slot 做 abort/reset、控制器软复位/重新初始化、单次重试，或至少只失败当前请求后可恢复。
3. 降低放大效应：`hc_off()` 后的 `ENXIO` 对上层文件读/页失效应尽量走可重试路径而不是全系统 SIGBUS；评估批量槽位在超时时的顺序等待问题（见 `docs/driver-review/storage.md`）。
4. 修复后需长时间/多次开关机与重负载读盘验证，单独出 `glNNN` 并记录复现次数。
