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
[EVICT-SUM] cycles=3 evicted=1876 freed=1.61 GB offload_queued=1701 push_skip=0 force_drop=0
[OFFLOAD-Q] clients=8 depth=12480 depth_max=3680 pinned=10.70 GB pinned_max=32.00 GB promo_depth=37 offload_disabled_clients=0
```

判读要点：

- `[EVICT-GATE]` **无论是否触发都打印**。`cap` 应等于 `seg_cnt × segment 容量`；若明显偏大说明分母膨胀（stale segment）。
- `used` 用的是"请求字节/容量"，而 `OffsetAllocator` 会把分配向 SmallFloat bin 向上取整（880KB 对象约 5~7%），
  所以 `used=0.95` 时物理已接近满。`largest_min` 掉到 KB 级即碎片化/满。
- `[EVICT-SUM] push_skip>0` = 有 key 因 offload 队列满/绑定不可用而被跳过（`offload_force_evict=false` 时这些 key **一个字节都不回收**）；
  `cycles>0 && evicted==0 && offload_queued>0` = "逐出在跑但只 pin 不回收"。
- `[OFFLOAD-Q] pinned` = 已被 pin（不可淘汰）且尚未交付给客户端的 DRAM 字节数，即 **backlog**。

### store-server

```
[OFFLOAD-TICK] keys=2060 buckets=5 bytes=1.78 GB group_us=600 query_us=2100 write_us=1370000 notify_us=18100 failed=0 period_ms=4370 duty=0.31 hb_interval_s=3
[SSD-EVICT] triggered=1 prepared_buckets=4 prepared_keys=2000 deleted_buckets=4 evict_us=64000 ssd_used=1.50 TB ssd_quota=1.50 TB
[READ-SUM] calls=1420 keys=36400 buckets=21800 bytes=31.20 GB single_key_bucket_ratio=0.91 read_us_sum=... read_us_max=6077 agg_thr_mb_s=1240
```

判读要点：

- `keys` = 本次 tick 从 master 队列取走的 backlog 深度；连续多个 tick 单调上涨 ⇒ 入队快于落盘。
- `duty` = `写盘时间 / (写盘时间 + 心跳 sleep)`；`0.31` 表示 69% 的潜在落盘能力被 sleep 浪费。
- `period_ms` = 相邻两次 tick 起点的间隔，可直接看出心跳节拍是否被打乱（backlog 深时会涨到 10s+）。
- `[SSD-EVICT] ssd_used ≈ ssd_quota` ⇒ SSD 已顶在配额线，**每次 offload 写都要就地驱逐等量数据**。
- `[READ-SUM] single_key_bucket_ratio` 高 ⇒ SSD 上大量 1-key bucket（读放大、每读一次一个 pread）。

## 5. 用日志做整段分析

```bash
# 门控/水位时间序列
grep '\[EVICT-GATE\]' master.log
# 逐出窗口（谁被逐出、为什么没回收）
grep -E '\[EVICT-SUM\]|\[EVICT-RESULT\]' master.log
# backlog
grep '\[OFFLOAD-Q\]' master.log
# offload 节拍与吞吐
grep '\[OFFLOAD-TICK\]' store.log
# 事故窗口：分配失败与慢 RPC
grep -E '\[ALLOC-SUM\] fail=[1-9]|\[SLOW-RPC\]|BatchPutStart failed' master.log
```

或用 `scripts/store_log_report.py` 一次出三张表（门控时序 / tick 表 / 自动定位事故窗口）。

## 6. 采集侧

改造后单 pod ≤2 行/s，**可以去掉日志采集的 6 万行/分钟限速**（当前限速正是关键行丢失的直接原因）。
建议按 `pod + 时间片` 归档保留 ≥1 小时，便于整段回看。
