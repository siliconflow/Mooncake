#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>

namespace mooncake {

/**
 * @brief Windowed counters backing the periodic INFO summary log lines.
 *
 * Rationale: under pressure the per-key VLOG(1) detail reached ~1e5 lines/s
 * while the log collector keeps ~1e3 lines/s, so the rare lines that explain an
 * incident were dropped. Instead of per-event lines, hot paths bump one relaxed
 * atomic here; a single ticker thread reads-and-resets the window every cadence
 * and emits one fixed-format line ([ALLOC-SUM] / [EVICT-SUM] / ...). That keeps
 * the signal with ~5 orders of magnitude fewer lines, and still yields a
 * complete time series in the log file for off-line analysis.
 *
 * All operations are relaxed atomics: these are diagnostics, not accounting, so
 * a lost update under a race costs a digit in a log line and nothing else.
 */
struct LogSummaryStats {
    // ---- allocation window (fed by OffsetAllocator::allocate) ----
    std::atomic<int64_t> alloc_ok{0};
    std::atomic<int64_t> alloc_fail{0};
    std::atomic<int64_t> alloc_ok_bytes{0};
    std::atomic<int64_t> alloc_fail_bytes{0};
    // Extremes observed inside the window. Sentinel MAX means "no sample".
    std::atomic<int64_t> free_min{std::numeric_limits<int64_t>::max()};
    std::atomic<int64_t> largest_min{std::numeric_limits<int64_t>::max()};
    std::atomic<int64_t> largest_max{0};
    // Largest single request that failed inside the window. Together with
    // free_min / largest_max this separates the two failure modes:
    //   free_min ~ 0                     -> the pool is genuinely full
    //   largest_max < fail_req_max       -> the pool has space but it is
    //                                       fragmented (or quota-limited)
    std::atomic<int64_t> alloc_fail_req_max{0};

    // ---- eviction window (fed by BatchEvict) ----
    std::atomic<int64_t> evict_cycles{0};
    std::atomic<int64_t> evict_evicted{0};
    std::atomic<int64_t> evict_freed_bytes{0};
    std::atomic<int64_t> offload_queued{0};
    std::atomic<int64_t> offload_push_skip{0};
    std::atomic<int64_t> offload_force_drop{0};
    // Offload tasks reaped by DiscardExpiredProcessingReplicas. Counted here
    // instead of logging one WARNING per key.
    std::atomic<int64_t> offload_expired{0};
    // Replicas released because their Put was abandoned mid-flight
    // (ReleaseExpiredDiscardedReplicas). Large values mean the client wrote
    // bytes the store never accounting for, i.e. the effective write rate is
    // lower than the allocation rate suggests.
    std::atomic<int64_t> evict_released_discarded{0};

    // ---- SSD read window (client side, fed by BucketStorageBackend::BatchLoad)
    // ----
    std::atomic<int64_t> read_calls{0};
    std::atomic<int64_t> read_keys{0};
    std::atomic<int64_t> read_buckets{0};
    std::atomic<int64_t> read_bytes{0};
    std::atomic<int64_t> read_us_sum{0};
    std::atomic<int64_t> read_us_max{0};
    std::atomic<int64_t> read_single_key_buckets{0};

    // ---- SSD eviction window (client side, fed by BucketStorageBackend) ----
    std::atomic<int64_t> ssd_evict_triggered{0};
    std::atomic<int64_t> ssd_evict_prepared_buckets{0};
    std::atomic<int64_t> ssd_evict_prepared_keys{0};
    std::atomic<int64_t> ssd_evict_deleted_buckets{0};
    std::atomic<int64_t> ssd_evict_us{0};
    std::atomic<int64_t> ssd_total_size{0};
    std::atomic<int64_t> ssd_quota{0};

    // ---- promotion window (master side, fed at the admission / completion /
    // expiry call sites) ----
    // MasterMetricManager already keeps the lifetime totals, but what an
    // operator needs to answer "is promotion keeping up?" is the per-window
    // breakdown *plus which gate rejected them*, so it is counted here as a
    // read-and-reset window.
    std::atomic<int64_t> promo_admitted{0};
    std::atomic<int64_t> promo_completed{0};
    std::atomic<int64_t> promo_failed{0};
    std::atomic<int64_t> promo_rejected_freq{0};
    std::atomic<int64_t> promo_rejected_wm{0};
    std::atomic<int64_t> promo_rejected_cap{0};
    std::atomic<int64_t> promo_expired{0};
    std::atomic<int64_t> promo_bytes{0};

    // ---- put window (master side, fed by PutStart) ----
    // put_items    : keys requested by clients
    // put_replicas : MEMORY replicas actually allocated for them
    //                (put_replicas / put_items = the effective replica_num)
    // promo_alloc  : replicas allocated for promotions (same allocator path)
    std::atomic<int64_t> put_items{0};
    std::atomic<int64_t> put_replicas{0};
    std::atomic<int64_t> promo_alloc{0};

    static LogSummaryStats& Instance() {
        static LogSummaryStats instance;
        return instance;
    }

    static void AtomicMin(std::atomic<int64_t>& slot, int64_t value) {
        int64_t current = slot.load(std::memory_order_relaxed);
        while (value < current &&
               !slot.compare_exchange_weak(current, value,
                                           std::memory_order_relaxed,
                                           std::memory_order_relaxed)) {
        }
    }

    static void AtomicMax(std::atomic<int64_t>& slot, int64_t value) {
        int64_t current = slot.load(std::memory_order_relaxed);
        while (value > current &&
               !slot.compare_exchange_weak(current, value,
                                           std::memory_order_relaxed,
                                           std::memory_order_relaxed)) {
        }
    }

    void RecordAllocOk(int64_t bytes) {
        alloc_ok.fetch_add(1, std::memory_order_relaxed);
        alloc_ok_bytes.fetch_add(bytes, std::memory_order_relaxed);
    }

    /**
     * @param free_space   allocator total_free_space after the failed attempt
     * @param largest_free allocator largest_free_region (fragmentation signal)
     */
    void RecordAllocFail(int64_t bytes, int64_t free_space,
                         int64_t largest_free) {
        alloc_fail.fetch_add(1, std::memory_order_relaxed);
        alloc_fail_bytes.fetch_add(bytes, std::memory_order_relaxed);
        AtomicMin(free_min, free_space);
        AtomicMin(largest_min, largest_free);
        AtomicMax(largest_max, largest_free);
        AtomicMax(alloc_fail_req_max, bytes);
    }

    void RecordEviction(int64_t evicted, int64_t freed_bytes,
                        int64_t queued, int64_t push_skipped,
                        int64_t force_dropped, int64_t released_discarded = 0) {
        evict_cycles.fetch_add(1, std::memory_order_relaxed);
        evict_evicted.fetch_add(evicted, std::memory_order_relaxed);
        evict_freed_bytes.fetch_add(freed_bytes, std::memory_order_relaxed);
        offload_queued.fetch_add(queued, std::memory_order_relaxed);
        offload_push_skip.fetch_add(push_skipped, std::memory_order_relaxed);
        offload_force_drop.fetch_add(force_dropped, std::memory_order_relaxed);
        evict_released_discarded.fetch_add(released_discarded,
                                           std::memory_order_relaxed);
    }

    struct AllocWindow {
        int64_t ok = 0;
        int64_t fail = 0;
        int64_t ok_bytes = 0;
        int64_t fail_bytes = 0;
        bool has_free_sample = false;
        int64_t free_min = 0;
        int64_t largest_min = 0;
        int64_t largest_max = 0;
        int64_t fail_req_max = 0;
    };

    AllocWindow TakeAllocWindow() {
        AllocWindow window;
        window.ok = alloc_ok.exchange(0, std::memory_order_relaxed);
        window.fail = alloc_fail.exchange(0, std::memory_order_relaxed);
        window.ok_bytes = alloc_ok_bytes.exchange(0, std::memory_order_relaxed);
        window.fail_bytes =
            alloc_fail_bytes.exchange(0, std::memory_order_relaxed);
        const int64_t free_min_sample =
            free_min.exchange(std::numeric_limits<int64_t>::max(),
                              std::memory_order_relaxed);
        const int64_t largest_min_sample =
            largest_min.exchange(std::numeric_limits<int64_t>::max(),
                                 std::memory_order_relaxed);
        window.largest_max = largest_max.exchange(0, std::memory_order_relaxed);
        window.fail_req_max =
            alloc_fail_req_max.exchange(0, std::memory_order_relaxed);
        if (free_min_sample != std::numeric_limits<int64_t>::max()) {
            window.has_free_sample = true;
            window.free_min = free_min_sample;
            window.largest_min = largest_min_sample;
        }
        return window;
    }

    struct EvictWindow {
        int64_t cycles = 0;
        int64_t evicted = 0;
        int64_t freed_bytes = 0;
        int64_t queued = 0;
        int64_t push_skip = 0;
        int64_t force_drop = 0;
        int64_t offload_expired = 0;
        int64_t released_discarded = 0;
    };

    EvictWindow TakeEvictWindow() {
        EvictWindow window;
        window.cycles = evict_cycles.exchange(0, std::memory_order_relaxed);
        window.evicted = evict_evicted.exchange(0, std::memory_order_relaxed);
        window.freed_bytes =
            evict_freed_bytes.exchange(0, std::memory_order_relaxed);
        window.queued = offload_queued.exchange(0, std::memory_order_relaxed);
        window.push_skip =
            offload_push_skip.exchange(0, std::memory_order_relaxed);
        window.force_drop =
            offload_force_drop.exchange(0, std::memory_order_relaxed);
        window.offload_expired =
            offload_expired.exchange(0, std::memory_order_relaxed);
        window.released_discarded =
            evict_released_discarded.exchange(0, std::memory_order_relaxed);
        return window;
    }

    struct ReadWindow {
        int64_t calls = 0;
        int64_t keys = 0;
        int64_t buckets = 0;
        int64_t bytes = 0;
        int64_t us_sum = 0;
        int64_t us_max = 0;
        int64_t single_key_buckets = 0;
    };

    void RecordRead(int64_t keys, int64_t buckets, int64_t bytes,
                    int64_t elapsed_us, int64_t single_key_buckets) {
        read_calls.fetch_add(1, std::memory_order_relaxed);
        read_keys.fetch_add(keys, std::memory_order_relaxed);
        read_buckets.fetch_add(buckets, std::memory_order_relaxed);
        read_bytes.fetch_add(bytes, std::memory_order_relaxed);
        read_us_sum.fetch_add(elapsed_us, std::memory_order_relaxed);
        AtomicMax(read_us_max, elapsed_us);
        read_single_key_buckets.fetch_add(single_key_buckets,
                                          std::memory_order_relaxed);
    }

    ReadWindow TakeReadWindow() {
        ReadWindow window;
        window.calls = read_calls.exchange(0, std::memory_order_relaxed);
        window.keys = read_keys.exchange(0, std::memory_order_relaxed);
        window.buckets = read_buckets.exchange(0, std::memory_order_relaxed);
        window.bytes = read_bytes.exchange(0, std::memory_order_relaxed);
        window.us_sum = read_us_sum.exchange(0, std::memory_order_relaxed);
        window.us_max = read_us_max.exchange(0, std::memory_order_relaxed);
        window.single_key_buckets =
            read_single_key_buckets.exchange(0, std::memory_order_relaxed);
        return window;
    }

    struct SsdEvictWindow {
        int64_t triggered = 0;
        int64_t prepared_buckets = 0;
        int64_t prepared_keys = 0;
        int64_t deleted_buckets = 0;
        int64_t evict_us = 0;
        int64_t total_size = 0;
        int64_t quota = 0;
    };

    void RecordSsdEvictTrigger(int64_t elapsed_us) {
        ssd_evict_triggered.fetch_add(1, std::memory_order_relaxed);
        ssd_evict_us.fetch_add(elapsed_us, std::memory_order_relaxed);
    }

    void RecordSsdEvictPrepared(int64_t buckets, int64_t keys) {
        ssd_evict_prepared_buckets.fetch_add(buckets, std::memory_order_relaxed);
        ssd_evict_prepared_keys.fetch_add(keys, std::memory_order_relaxed);
    }

    void RecordSsdEvictDeleted(int64_t buckets, int64_t elapsed_us) {
        ssd_evict_deleted_buckets.fetch_add(buckets, std::memory_order_relaxed);
        ssd_evict_us.fetch_add(elapsed_us, std::memory_order_relaxed);
    }

    void RecordSsdSizes(int64_t total_size, int64_t quota) {
        ssd_total_size.store(total_size, std::memory_order_relaxed);
        ssd_quota.store(quota, std::memory_order_relaxed);
    }

    SsdEvictWindow TakeSsdEvictWindow() {
        SsdEvictWindow window;
        window.triggered =
            ssd_evict_triggered.exchange(0, std::memory_order_relaxed);
        window.prepared_buckets =
            ssd_evict_prepared_buckets.exchange(0, std::memory_order_relaxed);
        window.prepared_keys =
            ssd_evict_prepared_keys.exchange(0, std::memory_order_relaxed);
        window.deleted_buckets =
            ssd_evict_deleted_buckets.exchange(0, std::memory_order_relaxed);
        window.evict_us = ssd_evict_us.exchange(0, std::memory_order_relaxed);
        window.total_size = ssd_total_size.load(std::memory_order_relaxed);
        window.quota = ssd_quota.load(std::memory_order_relaxed);
        return window;
    }

    // ---- promotion ----
    struct PromoWindow {
        int64_t admitted = 0;
        int64_t completed = 0;
        int64_t failed = 0;
        int64_t rejected_freq = 0;
        int64_t rejected_wm = 0;
        int64_t rejected_cap = 0;
        int64_t expired = 0;
        int64_t bytes = 0;
    };

    void RecordPromotionAdmitted() {
        promo_admitted.fetch_add(1, std::memory_order_relaxed);
    }

    void RecordPromotionCompleted(int64_t bytes) {
        promo_completed.fetch_add(1, std::memory_order_relaxed);
        if (bytes > 0) promo_bytes.fetch_add(bytes, std::memory_order_relaxed);
    }

    void RecordPromotionFailed() {
        promo_failed.fetch_add(1, std::memory_order_relaxed);
    }

    /** @param gate 0 = frequency sketch, 1 = DRAM watermark, 2 = queue cap */
    void RecordPromotionRejected(int gate) {
        if (gate == 0) {
            promo_rejected_freq.fetch_add(1, std::memory_order_relaxed);
        } else if (gate == 1) {
            promo_rejected_wm.fetch_add(1, std::memory_order_relaxed);
        } else {
            promo_rejected_cap.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void RecordOffloadTaskExpired() {
        offload_expired.fetch_add(1, std::memory_order_relaxed);
    }

    void RecordPromotionExpired() {
        promo_expired.fetch_add(1, std::memory_order_relaxed);
    }

    void RecordPromotionAllocAttempt() {
        promo_alloc.fetch_add(1, std::memory_order_relaxed);
    }

    PromoWindow TakePromotionWindow() {
        PromoWindow window;
        window.admitted = promo_admitted.exchange(0, std::memory_order_relaxed);
        window.completed =
            promo_completed.exchange(0, std::memory_order_relaxed);
        window.failed = promo_failed.exchange(0, std::memory_order_relaxed);
        window.rejected_freq =
            promo_rejected_freq.exchange(0, std::memory_order_relaxed);
        window.rejected_wm =
            promo_rejected_wm.exchange(0, std::memory_order_relaxed);
        window.rejected_cap =
            promo_rejected_cap.exchange(0, std::memory_order_relaxed);
        window.expired = promo_expired.exchange(0, std::memory_order_relaxed);
        window.bytes = promo_bytes.exchange(0, std::memory_order_relaxed);
        return window;
    }

    // ---- put ----
    struct PutWindow {
        int64_t items = 0;
        int64_t replicas = 0;
        int64_t promo_alloc = 0;
    };

    void RecordPutStart(int64_t items, int64_t replicas) {
        put_items.fetch_add(items, std::memory_order_relaxed);
        put_replicas.fetch_add(replicas, std::memory_order_relaxed);
    }

    PutWindow TakePutWindow() {
        PutWindow window;
        window.items = put_items.exchange(0, std::memory_order_relaxed);
        window.replicas = put_replicas.exchange(0, std::memory_order_relaxed);
        window.promo_alloc = promo_alloc.exchange(0, std::memory_order_relaxed);
        return window;
    }

    // ---- bucket write phases (client side, fed by
    // BucketStorageBackend::WriteBucket) ----
    // One bucket write is: open (O_CREAT|O_TRUNC, which must free the extents of
    // the previous 400 MB file when the filesystem is full) -> writev into the
    // page cache -> fdatasync (the only phase that waits for the device).
    // Summing these per window answers "is the write path slow because of the
    // device, the filesystem, or the syscall pattern" without a profiler:
    //   sync_us ~ 0            -> writes never reach the device (and durability
    //                             is not actually enforced)
    //   sync_us >> write_us    -> device / writeback bound
    //   open_us >> write_us    -> filesystem (truncate / extent allocation)
    std::atomic<int64_t> bw_buckets{0};
    std::atomic<int64_t> bw_bytes{0};
    std::atomic<int64_t> bw_open_us{0};
    std::atomic<int64_t> bw_write_us{0};
    std::atomic<int64_t> bw_sync_us{0};
    std::atomic<int64_t> bw_us_max{0};

    void RecordBucketWrite(int64_t bytes, int64_t open_us, int64_t write_us,
                           int64_t sync_us) {
        bw_buckets.fetch_add(1, std::memory_order_relaxed);
        bw_bytes.fetch_add(bytes, std::memory_order_relaxed);
        bw_open_us.fetch_add(open_us, std::memory_order_relaxed);
        bw_write_us.fetch_add(write_us, std::memory_order_relaxed);
        bw_sync_us.fetch_add(sync_us, std::memory_order_relaxed);
        AtomicMax(bw_us_max, open_us + write_us + sync_us);
    }

    struct BucketWriteWindow {
        int64_t buckets = 0;
        int64_t bytes = 0;
        int64_t open_us = 0;
        int64_t write_us = 0;
        int64_t sync_us = 0;
        int64_t us_max = 0;
    };

    BucketWriteWindow TakeBucketWriteWindow() {
        BucketWriteWindow window;
        window.buckets = bw_buckets.exchange(0, std::memory_order_relaxed);
        window.bytes = bw_bytes.exchange(0, std::memory_order_relaxed);
        window.open_us = bw_open_us.exchange(0, std::memory_order_relaxed);
        window.write_us = bw_write_us.exchange(0, std::memory_order_relaxed);
        window.sync_us = bw_sync_us.exchange(0, std::memory_order_relaxed);
        window.us_max = bw_us_max.exchange(0, std::memory_order_relaxed);
        return window;
    }

    // ---- offload non-IO phases (client side, fed by
    // BucketStorageBackend::BatchOffload and WriteBucket) ----
    // [OFFLOAD-TICK] already has the wall time of the write phase and the
    // open/writev/sync split of the syscalls. What is left over per bucket is
    // everything that is *not* the data write: the iovec build, the two master
    // RPCs (evict notify + offload notify), the metadata file, and the
    // exclusive-lock commit. Subtracting all of these from bucket_work_us gives
    // other_us, i.e. the part that is still unattributed (locks/queueing).
    std::atomic<int64_t> bp_build_us{0};
    std::atomic<int64_t> bp_meta_us{0};
    std::atomic<int64_t> bp_evict_rpc_us{0};
    std::atomic<int64_t> bp_notify_rpc_us{0};
    std::atomic<int64_t> bp_commit_us{0};

    void RecordOffloadBuild(int64_t us) {
        bp_build_us.fetch_add(us, std::memory_order_relaxed);
    }
    void RecordOffloadMeta(int64_t us) {
        bp_meta_us.fetch_add(us, std::memory_order_relaxed);
    }
    void RecordOffloadEvictRpc(int64_t us) {
        bp_evict_rpc_us.fetch_add(us, std::memory_order_relaxed);
    }
    void RecordOffloadNotifyRpc(int64_t us) {
        bp_notify_rpc_us.fetch_add(us, std::memory_order_relaxed);
    }
    void RecordOffloadCommit(int64_t us) {
        bp_commit_us.fetch_add(us, std::memory_order_relaxed);
    }

    struct OffloadPhaseWindow {
        int64_t build_us = 0;
        int64_t meta_us = 0;
        int64_t evict_rpc_us = 0;
        int64_t notify_rpc_us = 0;
        int64_t commit_us = 0;
    };

    OffloadPhaseWindow TakeOffloadPhaseWindow() {
        OffloadPhaseWindow w;
        w.build_us = bp_build_us.exchange(0, std::memory_order_relaxed);
        w.meta_us = bp_meta_us.exchange(0, std::memory_order_relaxed);
        w.evict_rpc_us =
            bp_evict_rpc_us.exchange(0, std::memory_order_relaxed);
        w.notify_rpc_us =
            bp_notify_rpc_us.exchange(0, std::memory_order_relaxed);
        w.commit_us = bp_commit_us.exchange(0, std::memory_order_relaxed);
        return w;
    }

    // ---- read-path phase window (client side, fed by FileStorage::BatchGet
    // and BucketStorageBackend::BatchLoad) ----
    // One store-side Get request (FileStorage::BatchGet) is:
    //   queue  : waiting in the coro_io pool before BatchGet starts
    //   alloc  : AllocateBatch (destination slice allocation)
    //   lock   : waiting for the shared metadata lock (BatchLoad step 1)
    //   plan   : building the per-bucket read plan under that lock
    //   io     : per-bucket open + pread + merge memcpy (already in [READ-SUM])
    //   total  : whole FileStorage::BatchGet
    // This is the split that answers "SSD read is 1 ms, why does the caller
    // see 10 ms" without a profiler.
    std::atomic<int64_t> rp_calls{0};
    std::atomic<int64_t> rp_queue_us{0};
    std::atomic<int64_t> rp_queue_us_max{0};
    std::atomic<int64_t> rp_alloc_us{0};
    std::atomic<int64_t> rp_alloc_us_max{0};
    std::atomic<int64_t> rp_lock_us{0};
    std::atomic<int64_t> rp_lock_us_max{0};
    std::atomic<int64_t> rp_plan_us{0};
    std::atomic<int64_t> rp_plan_us_max{0};
    std::atomic<int64_t> rp_total_us{0};
    std::atomic<int64_t> rp_total_us_max{0};
    std::atomic<int64_t> rp_buckets{0};
    std::atomic<int64_t> rp_open_us{0};
    std::atomic<int64_t> rp_pread_us{0};
    std::atomic<int64_t> rp_merge_us{0};

    // Called once per store-side BatchGet (FileStorage::BatchGet).
    void RecordReadCall(int64_t alloc_us, int64_t total_us) {
        rp_calls.fetch_add(1, std::memory_order_relaxed);
        rp_alloc_us.fetch_add(alloc_us, std::memory_order_relaxed);
        AtomicMax(rp_alloc_us_max, alloc_us);
        rp_total_us.fetch_add(total_us, std::memory_order_relaxed);
        AtomicMax(rp_total_us_max, total_us);
    }
    // Time spent waiting for the coro_io pool before BatchGet could start.
    void RecordReadQueue(int64_t us) {
        rp_queue_us.fetch_add(us, std::memory_order_relaxed);
        AtomicMax(rp_queue_us_max, us);
    }
    // BatchLoad step 1: shared-lock wait, then plan build.
    void RecordReadPlan(int64_t lock_us, int64_t plan_us) {
        rp_lock_us.fetch_add(lock_us, std::memory_order_relaxed);
        AtomicMax(rp_lock_us_max, lock_us);
        rp_plan_us.fetch_add(plan_us, std::memory_order_relaxed);
        AtomicMax(rp_plan_us_max, plan_us);
    }
    // Per-bucket IO phases (summed over buckets, like read_us_sum).
    void RecordReadBucketPhase(int64_t open_us, int64_t pread_us,
                               int64_t merge_us) {
        rp_buckets.fetch_add(1, std::memory_order_relaxed);
        rp_open_us.fetch_add(open_us, std::memory_order_relaxed);
        rp_pread_us.fetch_add(pread_us, std::memory_order_relaxed);
        rp_merge_us.fetch_add(merge_us, std::memory_order_relaxed);
    }

    struct ReadPhaseWindow {
        int64_t calls = 0;
        int64_t queue_us = 0;
        int64_t queue_us_max = 0;
        int64_t alloc_us = 0;
        int64_t alloc_us_max = 0;
        int64_t lock_us = 0;
        int64_t lock_us_max = 0;
        int64_t plan_us = 0;
        int64_t plan_us_max = 0;
        int64_t total_us = 0;
        int64_t total_us_max = 0;
        int64_t buckets = 0;
        int64_t open_us = 0;
        int64_t pread_us = 0;
        int64_t merge_us = 0;
    };

    ReadPhaseWindow TakeReadPhaseWindow() {
        ReadPhaseWindow w;
        w.calls = rp_calls.exchange(0, std::memory_order_relaxed);
        w.queue_us = rp_queue_us.exchange(0, std::memory_order_relaxed);
        w.queue_us_max = rp_queue_us_max.exchange(0, std::memory_order_relaxed);
        w.alloc_us = rp_alloc_us.exchange(0, std::memory_order_relaxed);
        w.alloc_us_max = rp_alloc_us_max.exchange(0, std::memory_order_relaxed);
        w.lock_us = rp_lock_us.exchange(0, std::memory_order_relaxed);
        w.lock_us_max = rp_lock_us_max.exchange(0, std::memory_order_relaxed);
        w.plan_us = rp_plan_us.exchange(0, std::memory_order_relaxed);
        w.plan_us_max = rp_plan_us_max.exchange(0, std::memory_order_relaxed);
        w.total_us = rp_total_us.exchange(0, std::memory_order_relaxed);
        w.total_us_max = rp_total_us_max.exchange(0, std::memory_order_relaxed);
        w.buckets = rp_buckets.exchange(0, std::memory_order_relaxed);
        w.open_us = rp_open_us.exchange(0, std::memory_order_relaxed);
        w.pread_us = rp_pread_us.exchange(0, std::memory_order_relaxed);
        w.merge_us = rp_merge_us.exchange(0, std::memory_order_relaxed);
        return w;
    }
};

}  // namespace mooncake
