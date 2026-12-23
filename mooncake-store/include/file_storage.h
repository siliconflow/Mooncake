#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

#include "client_service.h"
#include "client_buffer.hpp"
#include "storage_backend.h"
#include "pinned_buffer_pool.h"

namespace mooncake {

struct SsdMetric;

class FileStorage {
   public:
    FileStorage(const FileStorageConfig& config, std::shared_ptr<Client> client,
                const std::string& local_rpc_addr,
                SsdMetric* ssd_metric = nullptr);
    ~FileStorage();

    tl::expected<void, ErrorCode> Init();

    /**
     * @brief Result of BatchGet operation containing batch_id and buffer
     * pointers.
     */
    struct BatchGetResult {
        uint64_t batch_id;
        std::vector<uint64_t> pointers;
    };

    /**
     * @brief Reads multiple key-value (KV) entries from local storage and
     * forwards them to a remote node.
     * @param keys                 List of keys to read from the local KV store
     * @param sizes                Expected size in bytes for each value
     * @return tl::expected<BatchGetResult, ErrorCode> containing batch_id and
     * buffer pointers.
     */
    tl::expected<BatchGetResult, ErrorCode> BatchGet(
        const std::vector<std::string>& keys,
        const std::vector<int64_t>& sizes);

    FileStorageConfig config_;

    /**
     * @brief Releases buffer associated with a specific batch_id.
     * Called by remote client after transfer completion.
     * @param batch_id The unique identifier of the batch to release
     * @return true if batch was found and released, false otherwise
     */
    bool ReleaseBuffer(uint64_t batch_id);

   private:
    friend class FileStorageTest;
    friend class FileStoragePromotionTest;
    struct AllocatedBatch {
        uint64_t batch_id;
        std::vector<BufferHandle> handles;
        std::unordered_map<std::string, Slice> slices;
        std::chrono::steady_clock::time_point lease_timeout;
        std::vector<uint64_t> pointers;
        uint64_t total_size;

        AllocatedBatch() : batch_id(0), total_size(0) {}
        AllocatedBatch(AllocatedBatch&&) = default;
        AllocatedBatch& operator=(AllocatedBatch&&) = default;

        AllocatedBatch(const AllocatedBatch&) = delete;
        AllocatedBatch& operator=(const AllocatedBatch&) = delete;

        ~AllocatedBatch() = default;
    };

    /**
     * @brief Offload object data and metadata.
     * @return tl::expected<void, ErrorCode> indicating operation status.
     */
    tl::expected<void, ErrorCode> OffloadObjects(
        const std::vector<OffloadTaskItem>& offloading_objects);

    /**
     * @brief Performs a heartbeat operation for the FileStorage component.
     * 1. Sends object status (e.g., access frequency, size) to the master via
     * client.
     * 2. Receives feedback on which objects should be offloaded.
     * 3. Triggers asynchronous offloading of pending objects.
     * 4. Pulls and processes any pending L2->L1 promotion tasks queued by the
     *    master (mirror of step 1+2 in the reverse direction).
     * @return tl::expected<void, ErrorCode> indicating operation status.
     */
    tl::expected<void, ErrorCode> Heartbeat();

    /**
     * @brief Drives the L2->L1 promotion pipeline for one heartbeat tick.
     * Pulls promotion work from the master, stages a MEMORY replica for each
     * key, copies the bytes from local SSD into that replica, and notifies the
     * master on success. A failure on any single key is logged and skipped;
     * the master-side reaper decrements the source replica's refcnt and
     * erases the task entry on TTL expiry, and any orphaned PROCESSING
     * MEMORY replica is reaped via the standard discarded-replicas path.
     * @return tl::expected<void, ErrorCode> indicating operation status.
     */
    tl::expected<void, ErrorCode> ProcessPromotionTasks();

    // Single-key promotion body factored out of ProcessPromotionTasks so it
    // can be called by both the inline fallback path (when workers are not
    // running) and the background worker threads. Returns a structured result
    // so callers can compose failure reporting.
    struct PromotionExecutionResult {
        ErrorCode terminal_error{ErrorCode::OK};
        bool alloc_attempted{false};
        bool write_attempted{false};
        bool notify_success_attempted{false};
        bool notify_failure_attempted{false};
        bool completed{false};
    };
    PromotionExecutionResult ProcessPromotionTask(
        const PromotionTaskItem& task,
        const std::vector<std::string>& preferred_segments);

    // Hand a task to a background worker. Returns false (and the caller will
    // fall back to ReleasePromotionTask) when workers are not running or the
    // local queue is at capacity.
    bool EnqueuePromotionTask(const PromotionTaskItem& task);

    // Best-effort NotifyPromotionFailure; swallows errors because the master
    // reaper is the long-stop.
    void ReleasePromotionTask(const std::string& key,
                              const std::string& tenant_id);

    // Background worker main loop. Drains promotion_task_queue_ in batches of
    // promotion_drain_batch_size.
    void PromotionWorkerThreadFunc();

    tl::expected<bool, ErrorCode> IsEnableOffloading();

    tl::expected<void, ErrorCode> BatchLoad(
        std::unordered_map<std::string, Slice>& batch_object);

    tl::expected<void, ErrorCode> BatchQuerySegmentSlices(
        const std::vector<std::string>& keys, const std::string& tenant_id,
        std::unordered_map<std::string, std::vector<Slice>>& batched_slices);

    tl::expected<void, ErrorCode> RegisterLocalMemory();

    tl::expected<std::shared_ptr<AllocatedBatch>, ErrorCode> AllocateBatch(
        const std::vector<std::string>& keys,
        const std::vector<int64_t>& sizes);

    void ClientBufferGCThreadFunc();

    /**
     * @brief Re-registers all offloaded objects with the master.
     * Called after master restart recovery to sync SSD object metadata.
     * This is the same logic as the ScanMeta step in Init().
     */
    tl::expected<void, ErrorCode> ReRegisterOffloadedObjects();

    std::shared_ptr<Client> client_;
    SsdMetric* ssd_metric_{nullptr};
    std::string local_rpc_addr_;
    // Diagnostics for [OFFLOAD-TICK]: end of the previous offload tick's write
    // phase and whether one was recorded, so the tick period and the duty cycle
    // (write time / (write time + heartbeat sleep)) can be reported. Only ever
    // touched by the heartbeat thread.
    std::chrono::steady_clock::time_point last_offload_tick_end_{};
    std::chrono::steady_clock::time_point last_offload_tick_start_{};
    bool has_last_offload_tick_{false};

    // [HB-SUM] aggregates: one heartbeat loop iteration = OffloadObjectHeartbeat
    // RPC + the offload write phase + the promotion pull + the fixed sleep.
    // Without these phase timings the idle part of the loop cannot be attributed
    // (round-2 logs showed ~6.5s of unexplained gap between offload ticks).
    // Only ever touched by the heartbeat thread; emitted from that thread.
    struct HeartbeatPhaseWindow {
        int64_t cycles = 0;
        int64_t empty_heartbeats = 0;  // heartbeats that carried no offload work
        int64_t hb_rpc_us = 0;
        int64_t hb_rpc_us_max = 0;
        int64_t offload_us = 0;
        int64_t offload_us_max = 0;
        int64_t promo_pull_us = 0;
        int64_t promo_pull_us_max = 0;
        int64_t promo_pulled = 0;
        int64_t promo_rounds = 0;
        int64_t cycle_us = 0;
        int64_t cycle_us_max = 0;
    } hb_window_{};
    // Phases of the heartbeat that is *currently* running. They cannot be added
    // to hb_window_ yet: the cycle they belong to is only known when the next
    // heartbeat starts (cycle = start(n) - start(n-1)). Pairing them eagerly
    // made cycle_us and the phase sums come from different intervals, which is
    // why `other_us_avg` could go negative in the 12-15 logs.
    HeartbeatPhaseWindow hb_pending_{};
    // Set by ProcessPromotionTasks for [HB-SUM]; single-threaded (heartbeat).
    int64_t last_promo_pulled_{0};
    int64_t last_promo_rounds_{0};

    std::chrono::steady_clock::time_point last_hb_cycle_start_{};
    bool has_last_hb_cycle_{false};
    std::atomic<int64_t> last_hb_summary_ms_{0};
    static constexpr int64_t kHbSummaryIntervalMs = 5000;

    // [READ-SUM] emit gate (see FileStorage::Heartbeat).
    std::atomic<int64_t> last_read_summary_ms_{0};
    static constexpr int64_t kReadSummaryIntervalMs = 5000;
    // Pinned host memory pool for GPU D2H staging in OffloadObjects
    std::unique_ptr<PinnedBufferPool> pinned_buffer_pool_;
    std::shared_ptr<StorageBackendInterface> storage_backend_;
    std::shared_ptr<ClientBufferAllocator> client_buffer_allocator_;
    mutable Mutex client_buffer_mutex_;
    std::unordered_map<uint64_t, std::shared_ptr<AllocatedBatch>> GUARDED_BY(
        client_buffer_mutex_) client_buffer_allocated_batches_;
    std::atomic<uint64_t> next_batch_id_{1};

    mutable Mutex offloading_mutex_;
    bool GUARDED_BY(offloading_mutex_) enable_offloading_;
    // Set by Heartbeat() and read by the heartbeat thread loop (same thread):
    // true when the last round delivered an offload batch that was persisted
    // successfully, so the loop may skip the idle sleep. See
    // MOONCAKE_OFFLOAD_HEARTBEAT_DRAIN.
    bool last_heartbeat_had_work_{false};
    std::atomic<bool> heartbeat_running_;
    std::thread heartbeat_thread_;
    std::atomic<bool> client_buffer_gc_running_;
    std::thread client_buffer_gc_thread_;
    std::future<void> rescan_future_;
    std::atomic<bool> metadata_resync_pending_{false};

    // Background promotion workers. ProcessPromotionTasks pulls candidates
    // from the master and hands them to a pool of worker threads via
    // promotion_task_queue_, so the heartbeat path is not gated by per-key
    // SSD read + RDMA write latency. Workers drain the queue in batches of
    // config_.promotion_drain_batch_size.
    std::atomic<bool> promotion_workers_running_{false};
    std::vector<std::thread> promotion_worker_threads_;
    std::mutex promotion_queue_mutex_;
    std::condition_variable promotion_queue_cv_;
    std::deque<PromotionTaskItem> promotion_task_queue_;
};

}  // namespace mooncake
