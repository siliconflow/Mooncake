# Store 日志：级别约定与周期摘要行

> 适用范围：`mooncake_master`、`mooncake_store_service`（store-server）
> 相关改动：`store: demote per-key/per-bucket VLOG...`、`...RPC tracing behind VLOG(2)...`、
> `...windowed allocation counters...`、`...periodically`、`...on the store-server`

## 1. 为什么要改

压测期日志曾被逐 key 明细淹没：master 在一次分配失败突发中打出 **59,999 行 / 0.52 s ≈ 1.15×10⁵ 行/s**，
采集侧只保留 ~10³ 行/s，于是 **≈99% 的行被丢弃，而被丢掉的恰好是稀有的关键行**
（`[EVICT-TRIGGER]` / `[EVICT-DIAG]` / 队列深度 / `KEYS_ULTRA_LIMIT`）。

改造后：逐 key 明细降到 `VLOG(2/3)`，关键信号**提级**并聚合成固定格式的周期摘要行。
预期体量：**master ≤ 2 行/s，store-server ≤ 1.5 行/s**（对比改造前 ~10³ 行/s），
一个 5 分钟窗口只剩几百行，**日志本身即成为可整段分析的时间序列**。

## 2. 级别约定

| 级别 | 语义 | 内容 |
|---|---|---|
| `LOG(ERROR/WARNING)` | 需人/告警介入 | 失败原因、`[SLOW-RPC]`、`[Evict] ...`、`BatchPutStart failed ...` |
| `LOG(INFO)` | 状态与趋势 | 周期摘要行（`[EVICT-GATE]`/`[ALLOC-SUM]`/`[EVICT-SUM]`/`[OFFLOAD-Q]`/`[OFFLOAD-TICK]`/`[SSD-EVICT]`/`[READ-SUM]`）+ 低频状态迁移 |
| `VLOG(1)` | 单事件一行 | `Completed heartbeat with offloaded objects count=`、promotion 拉取等 |
| `VLOG(2)` | 排障时短时开启 | 逐 key 的 put/get/alloc/free、RPC request/response、`[OFFLOAD-PARTIAL]`、`[EVICT-RESULT]` 的逐轮明细（INFO 已有窗口汇总） |
| `VLOG(3)` | 深挖 | `ReplicateConfig` dump、`Replica #N: buffer_address`、逐 bucket 的 `batchload_bucket_done`、bucket id 全列表 |

## 3. 环境变量

| 变量 | 默认 | 说明 |
|---|---|---|
| `GLOG_v` | — | 生产压测建议 `0`。需要逐 key 明细时**短时间**开 `2`（建议同时 `GLOG_log_dir` 输出到本地文件 + `timeout`） |
| `MOONCAKE_RPC_VLOG_DEMOTION` | `1` | RPC 逐次 trace 的降级量：实际级别 = 调用点级别 + 该值。设 `0` 恢复改动前行为 |
| `MOONCAKE_SLOW_RPC_THRESHOLD_US` | `100000` | 超过该延迟的 RPC 会**无视 VLOG 级别**打 `[SLOW-RPC]`；`0` 关闭 |

## 4. 摘要行格式（视为契约，只允许追加字段）

### master（每 5 s，由逐出线程节流输出）

```
[EVICT-GATE] used=0.712 alloc=2006312 cap=2748779 seg_cnt=8 seg_used_min=0.62 seg_used_max=0.95 watermark=0.70 evict_ratio=0.05 need_evict=0 force_evict=1 offload_on_evict=1 q_limit=8000
[ALLOC-SUM] ok=18234 fail=311 ok_bytes=16.10 GB fail_bytes=273.42 MB free_min=56.00 KB largest_min=48.00 KB largest_max=1.83 MB
[EVICT-SUM] cycles=3 evicted=1876 freed=1.61 GB offload_queued=1701 push_skip=0 force_drop=0 offload_expired=0
[OFFLOAD-Q] clients=8 pending_hb=12480 pending_hb_max=3680 pinned=10.70 GB pinned_max=32.00 GB promo_depth=37 promo_depth_max=9 offload_disabled_clients=0
[PROMO-SUM] admitted=942 completed=931 failed=0 expired=0 rej_freq=5 rej_wm=77 rej_cap=7930 in_flight=50000 bytes=759.09 MB pending_hb=37
[PUT-SUM] items=23680 replicas=47360 replica_avg=2 promo_alloc=4680
```

判读要点：

- `[EVICT-GATE]` **无论是否触发都打印**。`cap` 应等于 `seg_cnt × segment 容量`；若明显偏大说明分母膨胀（stale segment）。
- `used` 用的是"请求字节/容量"，而 `OffsetAllocator` 会把分配向 SmallFloat bin 向上取整（880KB 对象约 5~7%），
  所以 `used=0.95` 时物理已接近满。`largest_min` 掉到 KB 级即碎片化/满。
- `[EVICT-SUM] push_skip>0` = 有 key 因 offload 队列满/绑定不可用而被跳过（`offload_force_evict=false` 时这些 key **一个字节都不回收**）；
  `cycles>0 && evicted==0 && offload_queued>0` = "逐出在跑但只 pin 不回收"。
- `[EVICT-SUM] offload_expired>0` = 有 offload 任务在 `put_start_release_timeout_sec` 内没等到客户端
  （通常意味着客户端重启/换 UUID 后的历史残留）。逐 key 的 WARNING 已降为 `VLOG(2)`，只保留这个计数。
- `[OFFLOAD-Q] pinned` = 已被 pin（不可淘汰）且尚未交付给客户端的 DRAM 字节数，**这才是 backlog**。
- `[OFFLOAD-Q] pending_hb` **不是**队列深度：`OffloadObjectHeartbeat` 每次把整张 map 取空，
  所以它是"该客户端上次心跳以来新压进来的 key 数"，读到 0 只说明刚发生过一次心跳。
- `[PROMO-SUM]` 是判断"promotion 到底卡在哪"的唯一入口：
  - `rej_cap` 远大于 `admitted` ⇒ 队列被限流（`promotion_queue_limit` 满），不是 DRAM 压力；
  - `rej_wm` 大 ⇒ DRAM 已在水位线以上，这是**期望行为**；
  - `expired>0` ⇒ 有 task 滞留超过 `put_start_release_timeout_sec`（通常是重启/重挂残留）。
- `[PUT-SUM] replica_avg` = 实际每个 key 分配到的 MEMORY 副本数。
  它 × 注入数据率 = DRAM 周转率；`replica_avg=2` 时，逐出压力是"看起来的 2 倍"。

### store-server

```
[OFFLOAD-TICK] keys=13042 buckets=27 bytes=10.64 GB group_us=15483 query_us=126496 write_us=11546069 bucket_work_us=45867224 para=3.97 failed=0 period_us=13995000 idle_us=6500000 duty=0.82 hb_interval_s=1
[SSD-EVICT] evict_checks=27 prepared_buckets=0 prepared_keys=0 deleted_buckets=0 evict_us=724 ssd_used=409.52 GB ssd_quota=1.37 TB ssd_free=972.23 GB
[HB-SUM] n=6 empty=2 cycle_us_avg=2100000 cycle_us_max=5000000 rpc_us_avg=180000 rpc_us_max=900000 offload_us_avg=1200000 offload_us_max=7000000 promo_us_avg=90000 promo_us_max=400000 promo_pulled=768 promo_rounds=12 other_us_avg=630000 hb_interval_s=1
[READ-SUM] window_ms=5002 calls=1420 keys=36400 buckets=21800 bytes=31.20 GB single_key_bucket_ratio=0.91 read_us_sum=... read_us_max=6077 agg_thr_mb_s=1240
```

判读要点：

- `keys` = 本次 tick 从 master 队列取走的 key 数。**注意 `[OFFLOAD-TICK]` 只在该次心跳真的有
  offload 工作时打印**，所以 `period_us` 是"两个有活的心跳之间的间隔"，不等于心跳周期；
  心跳周期看 `[HB-SUM] cycle_us_avg`。
- `write_us` = 并行写盘阶段的墙钟；`bucket_work_us` = 各 bucket `BatchOffload` 耗时之和（4 个线程并行）；
  `para = bucket_work_us / write_us` ≈ `write_threads` 说明写线程跑满，远小于它说明在等别的东西。
- `duty` = `(group+query+write) / period_us`，即**两次有活心跳之间**的忙碌占比。
- `idle_us` = 上次写盘结束到本次 tick 开始之间的空隙（含 sleep、心跳 RPC、promotion 拉取）。
- `[HB-SUM]` 把心跳循环拆开：`cycle_us_avg` = 真实心跳周期（含 sleep），
  `rpc/offload/promo_us_avg` = 三个阶段的耗时，`other_us_avg` = 没被这三段覆盖的部分（主要就是 sleep）。
  `promo_pulled/promo_rounds` 直接给出每个窗口从 master 拉了多少 promotion 任务。
- `[SSD-EVICT] ssd_used ≈ ssd_quota`（或 `ssd_free` 接近 0）⇒ SSD 顶在配额线，
  **每次 offload 写都要就地驱逐等量数据**。`evict_checks` 只表示"检查过要不要驱逐"，
  `prepared_buckets=0` 说明一个都没淘汰。
- `[READ-SUM] single_key_bucket_ratio` = **读计划里只请求 1 个 key 的 bucket 占比**（不是桶里装了多少 key）。
  它高说明调用方读批很碎：每个 key 一次 pread，桶内其它对象帮不上忙（无批量收益）。

## 5. 用日志做整段分析

```bash
# 门控/水位时间序列
grep '\[EVICT-GATE\]' master.log
# 逐出窗口（谁被逐出、为什么没回收）
grep -E '\[EVICT-SUM\]|\[EVICT-RESULT\]' master.log
# backlog
grep '\[OFFLOAD-Q\]' master.log
# offload 节拍与吞吐
grep -E '\[OFFLOAD-TICK\]|\[HB-SUM\]' store.log
# promotion 的准入/拒绝分解
grep '\[PROMO-SUM\]' master.log
# 每个 key 实际分到几个副本
grep '\[PUT-SUM\]' master.log
# 事故窗口：分配失败与慢 RPC
grep -E '\[ALLOC-SUM\] fail=[1-9]|\[SLOW-RPC\]|BatchPutStart failed' master.log
```

或用 `scripts/store_log_report.py` 一次出全部表（门控时序 / 逐出窗口 / backlog / promotion 准入 /
put 副本数 / 心跳相位 / tick 表 / slow RPC / 自动定位事故窗口）。

## 6. 采集侧

改造后单 pod ≤2 行/s，**可以去掉日志采集的 6 万行/分钟限速**（当前限速正是关键行丢失的直接原因）。
建议按 `pod + 时间片` 归档保留 ≥1 小时，便于整段回看。
