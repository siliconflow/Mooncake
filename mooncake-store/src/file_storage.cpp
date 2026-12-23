#include "file_storage.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "aligned_client_buffer.hpp"
#include "log_summary.h"
#include "storage_backend.h"
#include "client_metric.h"
#include "utils.h"
#include "device/accelerator_registry.h"
#ifdef USE_URING
#include "file_interface.h"
#endif

namespace mooncake {

namespace {

std::vector<OffloadTaskItem> BuildOffloadTasksFromStorageKeys(
    const std::vector<std::string>& storage_keys,
    const std::vector<StorageObjectMetadata>& metadatas) {
    std::vector<OffloadTaskItem> tasks;
    tasks.reserve(storage_keys.size());
    for (size_t i = 0; i < storage_keys.size(); ++i) {
        auto [tenant_id, key] = ParseTenantScopedStorageKey(storage_keys[i]);
        const int64_t size =
            i < metadatas.size() ? metadatas[i].data_size : int64_t{0};
        tasks.push_back(OffloadTaskItem{.tenant_id = std::move(tenant_id),
                                        .key = std::move(key),
                                        .size = size});
    }
    return tasks;
}

}  // namespace

FileStorageConfig FileStorageConfig::FromEnvironment() {
    FileStorageConfig config;

    auto storage_backend_descriptor =
        GetEnvStringOr("MOONCAKE_OFFLOAD_STORAGE_BACKEND_DESCRIPTOR",
                       "bucket_storage_backend");

    if (storage_backend_descriptor == "bucket_storage_backend") {
        config.storage_backend_type = StorageBackendType::kBucket;
    } else if (storage_backend_descriptor == "file_per_key_storage_backend") {
        config.storage_backend_type = StorageBackendType::kFilePerKey;
    } else if (storage_backend_descriptor ==
               "offset_allocator_storage_backend") {
        config.storage_backend_type = StorageBackendType::kOffsetAllocator;
    } else if (storage_backend_descriptor == "distributed_storage_backend") {
        config.storage_backend_type = StorageBackendType::kDistributed;
    } else {
        LOG(ERROR) << "Unknown storage backend.";
    }

    config.storage_filepath = GetEnvStringOr(
        "MOONCAKE_OFFLOAD_FILE_STORAGE_PATH", config.storage_filepath);

    config.local_buffer_size = GetEnvOr<int64_t>(
        "MOONCAKE_OFFLOAD_LOCAL_BUFFER_SIZE_BYTES", config.local_buffer_size);

    config.scanmeta_iterator_keys_limit = GetEnvOr<int64_t>(
        "MOONCAKE_OFFLOAD_SCANMETA_ITERATOR_KEYS_LIMIT",
        GetEnvOr<int64_t>("MOONCAKE_SCANMETA_ITERATOR_KEYS_LIMIT",
                          config.scanmeta_iterator_keys_limit));

    config.total_keys_limit = GetEnvOr<int64_t>(
        "MOONCAKE_OFFLOAD_TOTAL_KEYS_LIMIT", config.total_keys_limit);

    config.total_size_limit = GetEnvOr<int64_t>(
        "MOONCAKE_OFFLOAD_TOTAL_SIZE_LIMIT_BYTES", config.total_size_limit);

    config.heartbeat_interval_seconds =
        GetEnvOr<uint32_t>("MOONCAKE_OFFLOAD_HEARTBEAT_INTERVAL_SECONDS",
                           config.heartbeat_interval_seconds);
    config.client_buffer_gc_interval_seconds =
        GetEnvOr<uint32_t>("MOONCAKE_OFFLOAD_CLIENT_BUFFER_GC_INTERVAL_SECONDS",
                           config.client_buffer_gc_interval_seconds);

    config.client_buffer_gc_ttl_ms =
        GetEnvOr<uint64_t>("MOONCAKE_OFFLOAD_CLIENT_BUFFER_GC_TTL_MS",
                           config.client_buffer_gc_ttl_ms);

    config.promotion_worker_threads =
        GetEnvOr<uint32_t>("MOONCAKE_OFFLOAD_PROMOTION_WORKER_THREADS",
                           config.promotion_worker_threads);
    config.promotion_queue_capacity =
        GetEnvOr<uint32_t>("MOONCAKE_OFFLOAD_PROMOTION_QUEUE_CAPACITY",
                           config.promotion_queue_capacity);
    config.promotion_drain_batch_size =
        GetEnvOr<uint32_t>("MOONCAKE_OFFLOAD_PROMOTION_DRAIN_BATCH_SIZE",
                           config.promotion_drain_batch_size);
    config.offload_write_threads =
        GetEnvOr<uint32_t>("MOONCAKE_OFFLOAD_WRITE_THREADS",
                           config.offload_write_threads);
    config.offload_read_threads =
        GetEnvOr<uint32_t>("MOONCAKE_OFFLOAD_READ_THREADS",
                           config.offload_read_threads);
    config.offload_endpoint_threads =
        GetEnvOr<uint32_t>("MOONCAKE_OFFLOAD_ENDPOINT_THREADS",
                           config.offload_endpoint_threads);

    auto use_uring_str =
        GetEnvStringOr("MOONCAKE_OFFLOAD_USE_URING",
                       GetEnvStringOr("MOONCAKE_USE_URING", "false"));
    config.use_uring = (use_uring_str == "true" || use_uring_str == "1");

    return config;
}

bool FileStorageConfig::ValidatePath(std::string path) const {
    if (path.empty()) {
        LOG(ERROR) << "FileStorageConfig: storage_filepath is invalid";
        return false;
    }
    namespace fs = std::filesystem;
    // 1. Must be an absolute path
    if (!fs::path(path).is_absolute()) {
        LOG(ERROR)
            << "FileStorageConfig: storage_filepath must be an absolute path: "
            << path;
        return false;
    }

    // 2. Check if the path contains ".." components that could lead to path
    // traversal (static check)
    fs::path p(path);
    for (const auto& component : p) {
        if (component == "..") {
            LOG(ERROR) << "FileStorageConfig: path traversal is not allowed: "
                       << path;
            return false;
        }
    }

    struct stat stat_buf;

    // 3. Use stat() to check if the path exists
    if (::stat(path.c_str(), &stat_buf) != 0) {
        LOG(ERROR) << "FileStorageConfig: storage_filepath does not exist: "
                   << path;
        return false;
    }
    // Path exists — check if it is a directory
    if (!S_ISDIR(stat_buf.st_mode)) {
        LOG(ERROR) << "FileStorageConfig: storage_filepath is not a directory: "
                   << path;
        return false;
    }

    // (Optional) Check write permission
    if (::access(path.c_str(), W_OK) != 0) {
        LOG(ERROR) << "FileStorageConfig: no write permission on directory: "
                   << path;
        return false;
    }

    // 4. Additional security: prevent symlink bypass (optional)
    // Use lstat to avoid automatic dereferencing of symbolic links
    struct stat lstat_buf;
    if (::lstat(path.c_str(), &lstat_buf) == 0) {
        if (S_ISLNK(lstat_buf.st_mode)) {
            LOG(ERROR) << "FileStorageConfig: symbolic link is not allowed: "
                       << path;
            return false;
        }
    }

    return true;
}

bool FileStorageConfig::Validate() const {
    if (!ValidatePath(storage_filepath)) {
        return false;
    }
    if (total_keys_limit <= 0) {
        LOG(ERROR) << "FileStorageConfig: total_keys_limit must > 0";
        return false;
    }
    if (total_size_limit == 0) {
        LOG(ERROR) << "FileStorageConfig: total_size_limit should not be zero";
        return false;
    }
    if (heartbeat_interval_seconds <= 0) {
        LOG(ERROR) << "FileStorageConfig: heartbeat_interval_seconds must > 0";
        return false;
    }
    return true;
}

FileStorage::FileStorage(const FileStorageConfig& config,
                         std::shared_ptr<Client> client,
                         const std::string& local_rpc_addr,
                         SsdMetric* ssd_metric)
    : config_(config),
      client_(client),
      ssd_metric_(ssd_metric),
      local_rpc_addr_(local_rpc_addr),
      pinned_buffer_pool_(std::make_unique<PinnedBufferPool>()),
      client_buffer_allocator_(AlignedClientBufferAllocator::create(
          config.local_buffer_size, client ? client->GetProtocol() : "")) {
    if (!config.Validate()) {
        throw std::invalid_argument("Invalid FileStorage configuration");
    }

    auto create_storage_backend_result = CreateStorageBackend(config_);
    if (!create_storage_backend_result) {
        LOG(ERROR) << "Failed to create storage backend";
        throw std::runtime_error("Failed to create storage backend");
    }

    storage_backend_ = create_storage_backend_result.value();

    // Register the client buffer with the process-wide io_uring fixed-buffer
    // mechanism. This must happen before any I/O threads start so that they
    // can lazily pick up the registration on their first I/O call.
#ifdef USE_URING
    if (config.use_uring) {
        auto aligned_allocator =
            std::static_pointer_cast<AlignedClientBufferAllocator>(
                client_buffer_allocator_);
        if (aligned_allocator) {
            void* base_ptr = aligned_allocator->get_base_pointer();
            size_t size = aligned_allocator->get_total_size();
            if (UringFile::register_global_buffer(base_ptr, size)) {
                LOG(INFO) << "Successfully registered buffer with UringFile: "
                          << "base=" << base_ptr << ", size=" << size;
            } else {
                LOG(WARNING) << "Failed to register buffer with UringFile";
            }
        }
    }
#endif
}

FileStorage::~FileStorage() {
    LOG(INFO) << "Shutdown FileStorage...";
    heartbeat_running_ = false;
    if (heartbeat_thread_.joinable()) {
        heartbeat_thread_.join();
    }
    client_buffer_gc_running_ = false;
    if (client_buffer_gc_thread_.joinable()) {
        client_buffer_gc_thread_.join();
    }
    promotion_workers_running_.store(false);
    promotion_queue_cv_.notify_all();
    for (auto& worker : promotion_worker_threads_) {
        if (worker.joinable()) {
            worker.join();
        }
    }
}

tl::expected<void, ErrorCode> FileStorage::Init() {
    auto register_memory_result = RegisterLocalMemory();
    if (!register_memory_result) {
        LOG(ERROR) << "Failed to register local memory: "
                   << register_memory_result.error();
        return register_memory_result;
    }
    auto init_storage_backend_result = storage_backend_->Init();
    if (!init_storage_backend_result) {
        LOG(ERROR) << "Failed to init storage backend: "
                   << init_storage_backend_result.error();
        return init_storage_backend_result;
    }
    auto enable_offloading_result = IsEnableOffloading();
    if (enable_offloading_result.has_value()) {
        LOG(INFO) << "IsEnableOffloading result: "
                  << (enable_offloading_result.value() ? "true" : "false");
    } else {
        LOG(INFO) << "IsEnableOffloading result: error: "
                  << enable_offloading_result.error();
    }
    if (!enable_offloading_result) {
        LOG(ERROR) << "Failed to get enable persist result, error : "
                   << enable_offloading_result.error();
        return tl::make_unexpected(enable_offloading_result.error());
    }
    {
        MutexLocker locker(&offloading_mutex_);
        enable_offloading_ = enable_offloading_result.value();
        auto mount_file_storage_result =
            client_->MountLocalDiskSegment(enable_offloading_);
        if (!mount_file_storage_result) {
            LOG(ERROR) << "Failed to mount file storage: "
                       << mount_file_storage_result.error();
            return mount_file_storage_result;
        }
    }
    // Report configured SSD capacity to Master so it can populate
    // file_total_capacity_ (the denominator in "SSD Storage: X / Y").
    // Called once at init; old Masters that lack this RPC will log an error
    // but FileStorage continues normally.
    if (config_.total_size_limit > 0) {
        auto cap_result = client_->ReportSsdCapacity(config_.total_size_limit);
        if (!cap_result) {
            LOG(WARNING) << "ReportSsdCapacity failed (old Master?): "
                         << cap_result.error();
        }
    }

    auto scan_meta_result = storage_backend_->ScanMeta(
        [this](const std::vector<std::string>& keys,
               std::vector<StorageObjectMetadata>& metadatas) {
            for (auto& metadata : metadatas) {
                metadata.transport_endpoint = local_rpc_addr_;
            }
            auto tasks = BuildOffloadTasksFromStorageKeys(keys, metadatas);
            auto add_object_result =
                client_->NotifyOffloadSuccess(tasks, metadatas);
            if (!add_object_result) {
                LOG(ERROR) << "Failed to add object to master: "
                           << add_object_result.error();
                return add_object_result.error();
            }
            return ErrorCode::OK;
        });

    if (!scan_meta_result) {
        LOG(ERROR) << "Failed to scan meta and send to master: "
                   << scan_meta_result.error();
        return scan_meta_result;
    }

    heartbeat_running_.store(true);
    // MOONCAKE_OFFLOAD_HEARTBEAT_DRAIN=1 (default): when a heartbeat actually
    // delivered offload work, the master's per-client queue may still hold more
    // (it hands out the whole map each round), so go straight into the next
    // round instead of paying a full idle interval per batch. The idle interval
    // is still exactly `heartbeat_interval_seconds`, so the steady-state RPC
    // cadence is unchanged when there is nothing to do.
    //
    // Safe because OffloadObjectHeartbeat already removed those tasks from the
    // master's queue: the client is the only possible writer of that batch, and
    // an extra round merely discovers "nothing more" before falling back to the
    // normal sleep. Set to 0 to restore the always-sleep behaviour.
    const bool heartbeat_drain_when_busy =
        GetEnvOr<int64_t>("MOONCAKE_OFFLOAD_HEARTBEAT_DRAIN", 1) != 0;
    heartbeat_thread_ = std::thread([this, heartbeat_drain_when_busy]() {
        LOG(INFO) << "Starting periodic task with interval: "
                  << config_.heartbeat_interval_seconds
                  << "s, running is: " << heartbeat_running_.load()
                  << ", drain_when_busy=" << heartbeat_drain_when_busy;
        while (heartbeat_running_.load()) {
            Heartbeat();
            if (heartbeat_drain_when_busy && last_heartbeat_had_work_) {
                continue;
            }
            std::this_thread::sleep_for(
                std::chrono::seconds(config_.heartbeat_interval_seconds));
        }
    });
    client_buffer_gc_running_.store(true);
    client_buffer_gc_thread_ =
        std::thread(&FileStorage::ClientBufferGCThreadFunc, this);
    if (config_.promotion_worker_threads > 0) {
        promotion_workers_running_.store(true);
        const uint32_t worker_count = config_.promotion_worker_threads;
        promotion_worker_threads_.reserve(worker_count);
        for (uint32_t i = 0; i < worker_count; ++i) {
            promotion_worker_threads_.emplace_back(
                &FileStorage::PromotionWorkerThreadFunc, this);
        }
    }
    return {};
}

tl::expected<FileStorage::BatchGetResult, ErrorCode> FileStorage::BatchGet(
    const std::vector<std::string>& keys, const std::vector<int64_t>& sizes) {
    auto start_time = std::chrono::steady_clock::now();
    auto allocate_res = AllocateBatch(keys, sizes);
    const int64_t alloc_us =
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - start_time)
            .count();
    if (!allocate_res) {
        LOG(ERROR) << "Failed to allocate batch objects";
        return tl::make_unexpected(allocate_res.error());
    }
    auto allocated_batch = allocate_res.value();
    auto result = BatchLoad(allocated_batch->slices);
    if (!result) {
        LOG(ERROR) << "Batch load object failed,err_code = " << result.error();
        return tl::make_unexpected(result.error());
    }

    // After BatchLoad, slice.ptr may have been adjusted by offset_in_buffer
    // (for O_DIRECT aligned reads). Update pointers to reflect actual data
    // positions.
    for (size_t i = 0; i < keys.size(); ++i) {
        auto it = allocated_batch->slices.find(keys[i]);
        if (it != allocated_batch->slices.end()) {
            allocated_batch->pointers[i] =
                reinterpret_cast<uintptr_t>(it->second.ptr);
        }
    }

    uint64_t batch_id = allocated_batch->batch_id;
    BatchGetResult batch_result{batch_id, allocated_batch->pointers};

    MutexLocker locker(&client_buffer_mutex_);
    client_buffer_allocated_batches_.emplace(batch_id,
                                             std::move(allocated_batch));
    auto end_time = std::chrono::steady_clock::now();
    auto elapsed_time = std::chrono::duration_cast<std::chrono::microseconds>(
                            end_time - start_time)
                            .count();
    VLOG(3) << "Time taken for FileStorage::BatchGet: " << elapsed_time
            << "us, key size: " << keys.size() << ", batch_id: " << batch_id;
    // Read-path phase summary (see [READ-SUM]): alloc vs whole request. The
    // per-bucket IO and the metadata plan are recorded deeper (BatchLoad).
    LogSummaryStats::Instance().RecordReadCall(
        alloc_us, static_cast<int64_t>(elapsed_time));
    return batch_result;
}

tl::expected<void, ErrorCode> FileStorage::OffloadObjects(
    const std::vector<OffloadTaskItem>& offloading_objects) {
    if (offloading_objects.empty()) {
        return {};
    }
    // ---- per-tick diagnostics -------------------------------------------------
    // One line per offload tick instead of one line per bucket (the per-bucket
    // logs used to be ~190k lines per 4min window on a single store-server and
    // drowned the log collector). See docs/logging-optimization-for-ssd-offload.md.
    const auto tick_start = std::chrono::steady_clock::now();
    int64_t tick_bytes = 0;
    {
        int64_t total_bytes = 0;
        for (const auto& task : offloading_objects) {
            if (task.size > 0) total_bytes += task.size;
        }
        tick_bytes = total_bytes;
    }
    std::atomic<int64_t> query_us_sum{0};
    std::atomic<int64_t> offload_us_sum{0};
    // -------------------------------------------------------------------------
    std::unordered_map<std::string, int64_t> storage_object_sizes;
    std::unordered_map<std::string, OffloadTaskItem> task_by_storage_key;
    storage_object_sizes.reserve(offloading_objects.size());
    task_by_storage_key.reserve(offloading_objects.size());
    for (const auto& task : offloading_objects) {
        const auto storage_key =
            MakeTenantScopedStorageKey(task.tenant_id, task.key);
        storage_object_sizes.emplace(storage_key, task.size);
        task_by_storage_key.emplace(storage_key, task);
    }

    std::vector<std::vector<std::string>> buckets_keys;
    if (auto bucket_backend =
            std::dynamic_pointer_cast<BucketStorageBackend>(storage_backend_)) {
        auto allocate_res = bucket_backend->AllocateOffloadingBuckets(
            storage_object_sizes, buckets_keys);
        if (!allocate_res) {
            LOG(ERROR) << "AllocateOffloadingBuckets failed with error: "
                       << allocate_res.error();
            return allocate_res;
        }
    } else {
        std::vector<std::string> keys;
        keys.reserve(storage_object_sizes.size());
        for (const auto& it : storage_object_sizes) {
            keys.emplace_back(it.first);
        }
        buckets_keys.emplace_back(std::move(keys));
    }
    const auto group_end = std::chrono::steady_clock::now();

    auto complete_handler =
        [this, &task_by_storage_key](
            const std::vector<std::string>& keys,
            std::vector<StorageObjectMetadata>& metadatas) -> ErrorCode {
        VLOG(1) << "Success to store objects, keys count: " << keys.size();
        for (auto& metadata : metadatas) {
            metadata.transport_endpoint = local_rpc_addr_;
        }
        std::vector<OffloadTaskItem> tasks;
        tasks.reserve(keys.size());
        for (const auto& key : keys) {
            auto it = task_by_storage_key.find(key);
            if (it == task_by_storage_key.end()) {
                LOG(ERROR) << "Offload task not found for storage key";
                return ErrorCode::INVALID_KEY;
            }
            tasks.push_back(it->second);
        }
        auto result = client_->NotifyOffloadSuccess(tasks, metadatas);
        if (!result) {
            LOG(ERROR) << "[OFFLOAD] NotifyOffloadSuccess failed with error: "
                       << result.error() << " keys count: " << keys.size();
            return result.error();
        }
        return ErrorCode::OK;
    };

    // Collect keys drained from master queue but not actually offloaded.
    // Report them back with data_size=-1 sentinel so the master can clean up
    // orphaned offloading_tasks and release source replica refcounts.
    std::vector<OffloadTaskItem> failed_tasks;
    std::unordered_set<std::string> all_bucket_keys;
    std::mutex failed_tasks_mutex;

    // The loop body is captured as a lambda so it can be dispatched either
    // serially (offload_write_threads <= 1) or in parallel via a thread pool.
    auto process_bucket = [&](const std::vector<std::string>& keys)
        -> std::optional<ErrorCode> {
        std::vector<OffloadTaskItem> local_failed;
        {
            std::lock_guard<std::mutex> lk(failed_tasks_mutex);
            for (const auto& k : keys) all_bucket_keys.insert(k);
        }
        std::unordered_map<std::string, std::vector<Slice>> batch_object;
        std::unordered_map<std::string, std::vector<std::string>>
            storage_keys_by_tenant;
        for (const auto& storage_key : keys) {
            const auto it = task_by_storage_key.find(storage_key);
            if (it != task_by_storage_key.end()) {
                storage_keys_by_tenant[it->second.tenant_id].push_back(
                    storage_key);
            }
        }
        for (const auto& [tenant_id, storage_keys] : storage_keys_by_tenant) {
            std::vector<std::string> user_keys;
            user_keys.reserve(storage_keys.size());
            for (const auto& storage_key : storage_keys) {
                user_keys.push_back(task_by_storage_key.at(storage_key).key);
            }
            std::unordered_map<std::string, std::vector<Slice>>
                user_batch_object;
            const auto query_begin = std::chrono::steady_clock::now();
            auto query_result = BatchQuerySegmentSlices(user_keys, tenant_id,
                                                        user_batch_object);
            query_us_sum.fetch_add(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - query_begin)
                    .count(),
                std::memory_order_relaxed);
            // BatchQuerySegmentSlices is now best-effort: it always returns
            // OK. Keys present in user_batch_object go to batch_object; the
            // rest are reported as failed.
            for (const auto& storage_key : storage_keys) {
                const auto& task = task_by_storage_key.at(storage_key);
                auto it = user_batch_object.find(task.key);
                if (it != user_batch_object.end()) {
                    batch_object.emplace(storage_key, std::move(it->second));
                } else {
                    local_failed.push_back(task);
                }
            }
        }
        if (batch_object.empty()) {
            std::lock_guard<std::mutex> lk(failed_tasks_mutex);
            for (auto& t : local_failed) failed_tasks.push_back(std::move(t));
            return std::nullopt;
        }

        auto eviction_handler = [this](const std::vector<std::string>&
                                           evicted_keys) {
            if (evicted_keys.empty()) return;
            std::unordered_map<std::string, std::vector<std::string>>
                keys_by_tenant;
            for (const auto& storage_key : evicted_keys) {
                auto [tenant_id, key] =
                    ParseTenantScopedStorageKey(storage_key);
                keys_by_tenant[tenant_id].push_back(key);
            }
            for (const auto& [tenant_id, keys] : keys_by_tenant) {
                auto results = client_->BatchEvictDiskReplica(
                    keys, tenant_id, ReplicaType::LOCAL_DISK);
                for (size_t i = 0; i < results.size(); ++i) {
                    if (!results[i]) {
                        LOG(WARNING)
                            << "Failed to notify master about evicted local "
                               "disk key: "
                            << keys[i] << ", tenant_id=" << tenant_id
                            << ", error: " << results[i].error();
                    }
                }
            }
        };

        // D2H staging: replace device slices with host memory slices
        // so that storage_backend (ConcatSlicesToString / BuildBucket /
        // WriteBucket) always receives host pointers.
        std::unordered_map<std::string, std::vector<Slice>> host_batch_object;
        std::vector<PinnedBufferPool::Buffer> staging_bufs;
        auto runtime_accelerator =
            device::GetAcceleratorRegistry().RuntimeAccelerators();

        for (auto& [obj_key, slices] : batch_object) {
            std::vector<Slice> host_slices;
            bool obj_success = true;
            for (const auto& slice : slices) {
                device::PointerInfo info{};
                auto* device =
                    runtime_accelerator.FindDeviceForPointer(slice.ptr, &info);
                if (device) {
                    device->SetContext(info.device_id);
                    auto buf = pinned_buffer_pool_->Acquire(slice.size);
                    if (!device->Copy(buf.data, slice.ptr, slice.size,
                                      device::CopyDirection::kDeviceToHost)) {
                        LOG(ERROR) << "D2H staging failed for key: " << obj_key;
                        pinned_buffer_pool_->Release(std::move(buf));
                        obj_success = false;
                        local_failed.push_back(task_by_storage_key.at(obj_key));
                        break;
                    }
                    host_slices.emplace_back(Slice{buf.data, slice.size});
                    staging_bufs.push_back(std::move(buf));
                } else {
                    host_slices.push_back(slice);
                }
            }
            if (obj_success) {
                host_batch_object[obj_key] = std::move(host_slices);
            }
        }

        auto offload_start = std::chrono::steady_clock::now();
        auto bucket_complete_handler =
            [this, offload_start, complete_handler](
                const std::vector<std::string>& bucket_keys,
                std::vector<StorageObjectMetadata>& metadatas) -> ErrorCode {
            auto res = complete_handler(bucket_keys, metadatas);
            if (res == ErrorCode::OK && ssd_metric_) {
                auto elapsed_us =
                    std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - offload_start)
                        .count();
                int64_t total_bytes = 0;
                for (const auto& metadata : metadatas) {
                    total_bytes += metadata.data_size;
                }
                ssd_metric_->ssd_write_ops.inc(bucket_keys.size());
                ssd_metric_->ssd_write_bytes.inc(total_bytes);
                ssd_metric_->ssd_write_latency_us.observe(elapsed_us);
                ssd_metric_->ssd_write_latency_summary.observe(elapsed_us);
                ssd_metric_->ssd_total_ops.inc(bucket_keys.size());
                ssd_metric_->ssd_total_bytes.inc(total_bytes);
                ssd_metric_->ssd_total_latency_us.observe(elapsed_us);
                ssd_metric_->ssd_total_latency_summary.observe(elapsed_us);
            }
            return res;
        };
        const auto offload_begin = std::chrono::steady_clock::now();
        auto offload_res = storage_backend_->BatchOffload(
            host_batch_object, bucket_complete_handler, eviction_handler);
        offload_us_sum.fetch_add(
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - offload_begin)
                .count(),
            std::memory_order_relaxed);

        // Release staging buffers back to pool.
        for (auto& buf : staging_bufs) {
            pinned_buffer_pool_->Release(std::move(buf));
        }
        if (!offload_res) {
            LOG(ERROR) << "Failed to store objects with error: "
                       << offload_res.error();
            if (offload_res.error() == ErrorCode::KEYS_ULTRA_LIMIT) {
                MutexLocker locker(&offloading_mutex_);
                enable_offloading_ = false;
                return offload_res.error();
            }
            if (offload_res.error() == ErrorCode::INVALID_READ) {
                for (const auto& [key, _] : host_batch_object) {
                    local_failed.push_back(task_by_storage_key.at(key));
                }
            } else {
                return offload_res.error();
            }
        }
        std::lock_guard<std::mutex> lk(failed_tasks_mutex);
        for (auto& t : local_failed) failed_tasks.push_back(std::move(t));
        return std::nullopt;
    };

    const uint32_t write_threads =
        std::max<uint32_t>(1, config_.offload_write_threads);
    if (write_threads == 1 || buckets_keys.size() <= 1) {
        // Serial path — preserves prior behavior and avoids thread-pool
        // overhead for the single-bucket (or disabled) case.
        for (const auto& keys : buckets_keys) {
            auto err = process_bucket(keys);
            if (err.has_value()) {
                return tl::make_unexpected(err.value());
            }
        }
    } else {
        // Parallel path — dispatch independent buckets concurrently.
        // Each bucket is a separate file on SSD with no shared write state,
        // so writes can safely overlap. A bounded set of worker threads pulls
        // buckets from a shared index, capping memory pressure regardless of
        // how many buckets GroupOffloadingKeysByBucket produced.
        const size_t n = buckets_keys.size();
        std::atomic<size_t> next_index{0};
        std::atomic<bool> first_error_set{false};
        std::optional<ErrorCode> first_error;  // protected by result_mutex
        std::mutex result_mutex;

        auto worker = [&]() {
            for (;;) {
                if (first_error_set.load()) return;
                size_t i = next_index.fetch_add(1, std::memory_order_acq_rel);
                if (i >= n) return;
                auto err = process_bucket(buckets_keys[i]);
                if (err.has_value()) {
                    std::lock_guard<std::mutex> lk(result_mutex);
                    if (!first_error_set.exchange(true)) {
                        first_error = err.value();
                    }
                    return;
                }
            }
        };

        std::vector<std::thread> workers;
        workers.reserve(write_threads);
        for (uint32_t i = 0; i < write_threads; ++i) {
            workers.emplace_back(worker);
        }
        for (auto& w : workers) {
            if (w.joinable()) w.join();
        }
        if (first_error.has_value()) {
            return tl::make_unexpected(first_error.value());
        }
    }

    // ---- [OFFLOAD-TICK] / [SSD-EVICT] --------------------------------------
    // Emitted once per heartbeat-driven offload tick. This single pair of lines
    // replaces what used to be several hundred per-bucket VLOG(1) lines and
    // carries the numbers needed to reason about the DRAM->SSD pipeline:
    //   keys/buckets/bytes : how much the master handed over this tick
    //   group/query/write/notify_us : where the time went
    //   period_ms/duty     : real drain cadence (write time / (write + sleep))
    //   evicted_ssd/evict_us : SSD-side eviction forced by this tick
    {
        const auto write_end = std::chrono::steady_clock::now();
        const int64_t group_us =
            std::chrono::duration_cast<std::chrono::microseconds>(group_end -
                                                                  tick_start)
                .count();
        const int64_t write_us =
            std::chrono::duration_cast<std::chrono::microseconds>(write_end -
                                                                  group_end)
                .count();
        const int64_t total_us =
            std::chrono::duration_cast<std::chrono::microseconds>(write_end -
                                                                  tick_start)
                .count();

        // Timing semantics (round 2 got this wrong, keep it documented):
        //   period_us : tick_start(n) - tick_start(n-1)  -> the real cadence of
        //               offload-bearing ticks (NOT the heartbeat period: a
        //               heartbeat that carried no offload work logs nothing)
        //   idle_us   : tick_start(n) - write_end(n-1)   -> the gap between the
        //               end of the previous write phase and this tick
        //   duty      : busy_us / period_us  -> fraction of the cycle spent
        //               grouping+querying+writing
        //   para      : bucket_work_us / write_us -> effective write-thread
        //               parallelism (≈ write_threads when the pool is saturated)
        int64_t period_us = 0;
        int64_t idle_us = 0;
        double duty = 0.0;
        if (has_last_offload_tick_) {
            period_us = std::chrono::duration_cast<std::chrono::microseconds>(
                            tick_start - last_offload_tick_start_)
                            .count();
            idle_us = std::chrono::duration_cast<std::chrono::microseconds>(
                          tick_start - last_offload_tick_end_)
                          .count();
            if (period_us > 0) {
                duty = static_cast<double>(total_us) /
                       static_cast<double>(period_us);
                if (duty > 1.0) duty = 1.0;
            }
        }
        const int64_t bucket_work_us =
            offload_us_sum.load(std::memory_order_relaxed);
        // Read-and-reset the bucket-write phase window (fed by
        // BucketStorageBackend::WriteBucket on the write worker threads).
        // Taken here so the phases describe exactly the buckets of this tick.
        const auto bucket_write =
            LogSummaryStats::Instance().TakeBucketWriteWindow();
        // Same for the non-IO phases of BatchOffload (build / meta / the two
        // master RPCs / exclusive-lock commit). See RecordOffload* in
        // log_summary.h. Together with bucket_write and ssd_evict (prepare +
        // finalize) they partition bucket_work_us; the remainder is `other_us`.
        const auto bo =
            LogSummaryStats::Instance().TakeOffloadPhaseWindow();
        const auto ssd_evict =
            LogSummaryStats::Instance().TakeSsdEvictWindow();
        last_offload_tick_start_ = tick_start;
        last_offload_tick_end_ = write_end;
        has_last_offload_tick_ = true;

        LOG(INFO) << "[OFFLOAD-TICK] keys=" << task_by_storage_key.size()
                  << " buckets=" << buckets_keys.size()
                  << " bytes=" << byte_size_to_string(
                                        static_cast<uint64_t>(tick_bytes))
                  << " group_us=" << group_us
                  << " query_us="
                  << query_us_sum.load(std::memory_order_relaxed)
                  << " write_us=" << write_us
                  << " bucket_work_us=" << bucket_work_us
                  << " para="
                  << (write_us > 0
                          ? static_cast<double>(bucket_work_us) /
                                static_cast<double>(write_us)
                          : 0.0)
                  << " failed=" << failed_tasks.size()
                  << " period_us=" << period_us << " idle_us=" << idle_us
                  << " duty=" << duty
                  // Write-path phase split of the buckets written in this tick
                  // (see LogSummaryStats::RecordBucketWrite). Sums are over all
                  // buckets and all write threads, so compare them with each
                  // other, not with period_us:
                  //   open_us  : O_CREAT|O_TRUNC (must free the old 400 MB
                  //              file's extents -> filesystem cost)
                  //   writev_us: buffered copy into the page cache (CPU cost)
                  //   sync_us  : fdatasync, the only phase that waits for the
                  //              device (device cost + writeback throttling)
                  << " bw_buckets=" << bucket_write.buckets
                  << " bw_bytes=" << byte_size_to_string(
                                        static_cast<uint64_t>(
                                            bucket_write.bytes))
                  << " open_us=" << bucket_write.open_us
                  << " writev_us=" << bucket_write.write_us
                  << " sync_us=" << bucket_write.sync_us
                  << " sync_pct="
                  << (bucket_write.open_us + bucket_write.write_us +
                                  bucket_write.sync_us >
                              0
                          ? 100.0 * static_cast<double>(bucket_write.sync_us) /
                                static_cast<double>(
                                    bucket_write.open_us +
                                    bucket_write.write_us +
                                    bucket_write.sync_us)
                          : 0.0)
                  << " bw_us_max=" << bucket_write.us_max
                  << " mb_per_s="
                  << (write_us > 0 && bucket_write.bytes > 0
                          ? static_cast<double>(bucket_write.bytes) / 1e6 /
                                (static_cast<double>(write_us) / 1e6)
                          : 0.0)
                  // ---- non-IO phases of one bucket (patch 0016) ----
                  // All are summed over the tick's buckets, like bucket_work_us.
                  //   build_us     BuildBucket (iovec + metadata assembly)
                  //   meta_us      StoreBucketMetadata (.meta file write)
                  //   evict_rpc_us BatchEvictDiskReplica master RPC per bucket
                  //   notify_rpc_us NotifyOffloadSuccess master RPC per bucket
                  //   commit_us    exclusive mutex_ commit (dup-check + 486
                  //                map inserts + lru_index_)
                  //   evict_us     PrepareEviction+FinalizeEviction, taken from
                  //                the [SSD-EVICT] window (prepare + delete)
                  //   other_us     bucket_work_us minus everything above
                  << " build_us=" << bo.build_us
                  << " meta_us=" << bo.meta_us
                  << " evict_rpc_us=" << bo.evict_rpc_us
                  << " notify_rpc_us=" << bo.notify_rpc_us
                  << " commit_us=" << bo.commit_us
                  << " evict_us=" << ssd_evict.evict_us
                  << " other_us="
                  << std::max<int64_t>(
                         0, bucket_work_us -
                                (bucket_write.open_us + bucket_write.write_us +
                                 bucket_write.sync_us + bo.build_us +
                                 bo.meta_us + bo.evict_rpc_us +
                                 bo.notify_rpc_us + bo.commit_us +
                                 ssd_evict.evict_us))
                  << " hb_interval_s="
                  << config_.heartbeat_interval_seconds;

        // Instantaneous write rate of this tick and the FIFO horizon it implies
        // for this pod's SSD quota (horizon_s = quota / write_rate). Together
        // with the master's [CAP-SUM] W_dram_s this is the total residence
        // window W_total = W_dram_s + horizon_s. Per-tick values are noisy
        // (period_us varies with the eviction cadence), so aggregate over pods
        // and ticks offline before reading anything into a single line.
        const double write_mb_s =
            period_us > 0
                ? (static_cast<double>(tick_bytes) / 1e6) /
                      (static_cast<double>(period_us) / 1e6)
                : 0.0;
        const double ssd_horizon_s =
            write_mb_s > 0.0
                ? static_cast<double>(ssd_evict.quota) / (write_mb_s * 1e6)
                : 0.0;
        LOG(INFO) << "[SSD-EVICT] evict_checks=" << ssd_evict.triggered
                  << " prepared_buckets=" << ssd_evict.prepared_buckets
                  << " prepared_keys=" << ssd_evict.prepared_keys
                  << " deleted_buckets=" << ssd_evict.deleted_buckets
                  << " evict_us=" << ssd_evict.evict_us
                  << " ssd_used="
                  << byte_size_to_string(
                         static_cast<uint64_t>(ssd_evict.total_size))
                  << " ssd_quota="
                  << byte_size_to_string(
                         static_cast<uint64_t>(ssd_evict.quota))
                  << " ssd_free="
                  << byte_size_to_string(
                         static_cast<uint64_t>(
                             ssd_evict.quota > ssd_evict.total_size
                                 ? ssd_evict.quota - ssd_evict.total_size
                                 : 0))
                  << " write_mb_s=" << write_mb_s
                  << " horizon_s=" << ssd_horizon_s;
    }
    // ------------------------------------------------------------------------

    // Keys skipped by GroupOffloadingKeysByBucket don't appear in any bucket,
    // so they never reach BatchOffload or complete_handler.
    for (const auto& [storage_key, task] : task_by_storage_key) {
        if (all_bucket_keys.find(storage_key) == all_bucket_keys.end()) {
            failed_tasks.push_back(task);
        }
    }

    if (!failed_tasks.empty()) {
        std::vector<StorageObjectMetadata> failed_metadatas;
        failed_metadatas.reserve(failed_tasks.size());
        for (size_t i = 0; i < failed_tasks.size(); ++i) {
            failed_metadatas.push_back(StorageObjectMetadata{-1, 0, 0, -1, ""});
        }
        auto result =
            client_->NotifyOffloadSuccess(failed_tasks, failed_metadatas);
        if (!result) {
            LOG(WARNING) << "[OFFLOAD] NotifyOffloadSuccess for failed tasks "
                            "returned error: "
                         << result.error() << " count: " << failed_tasks.size();
        }
    }

    return {};
}

tl::expected<bool, ErrorCode> FileStorage::IsEnableOffloading() {
    auto is_enable_offloading_result = storage_backend_->IsEnableOffloading();
    if (!is_enable_offloading_result) {
        LOG(ERROR) << "Failed to get enabling offload: "
                   << is_enable_offloading_result.error();
        return tl::make_unexpected(is_enable_offloading_result.error());
    }

    auto enable_offloading = is_enable_offloading_result.value();

    return enable_offloading;
}

tl::expected<void, ErrorCode> FileStorage::Heartbeat() {
    if (client_ == nullptr) {
        LOG(ERROR) << "client is nullptr";
        return tl::make_unexpected(ErrorCode::INVALID_PARAMS);
    }

    // Join previous rescan if completed
    if (rescan_future_.valid() && rescan_future_.wait_for(std::chrono::seconds(
                                      0)) == std::future_status::ready) {
        rescan_future_ = std::future<void>();
    }

    // Retry metadata resync if previous attempt failed.
    if (metadata_resync_pending_.load() && !rescan_future_.valid()) {
        LOG(INFO) << "Retrying background metadata rescan";
        rescan_future_ = std::async(std::launch::async, [this]() {
            auto result = ReRegisterOffloadedObjects();
            if (!result) {
                LOG(ERROR) << "Background metadata rescan retry "
                           << "failed: " << result.error();
            } else {
                metadata_resync_pending_.store(false);
            }
        });
    }

    std::vector<OffloadTaskItem>
        offloading_objects;  // Objects selected for offloading
    // Drives the drain-when-busy loop in the heartbeat thread; only ever read
    // and written by that thread.
    last_heartbeat_had_work_ = false;

    // [HB-SUM] phase timing. The heartbeat loop is: this function + a fixed
    // sleep(heartbeat_interval_seconds). Measuring each phase here is the only
    // way to tell "the loop is slow because of the RPC" apart from "because of
    // the disk writes" apart from "because of the configured sleep".
    const auto hb_cycle_start = std::chrono::steady_clock::now();
    auto phase_mark = hb_cycle_start;
    // The period running from the previous heartbeat's start to this one is now
    // known, and hb_pending_ holds
    // exactly the phases that ran inside it, so commit them together. See the
    // hb_pending_ comment in file_storage.h.
    if (has_last_hb_cycle_) {
        const int64_t cycle_us =
            std::chrono::duration_cast<std::chrono::microseconds>(
                hb_cycle_start - last_hb_cycle_start_)
                .count();
        ++hb_window_.cycles;
        hb_window_.cycle_us += cycle_us;
        if (cycle_us > hb_window_.cycle_us_max) {
            hb_window_.cycle_us_max = cycle_us;
        }
        hb_window_.empty_heartbeats += hb_pending_.empty_heartbeats;
        hb_window_.hb_rpc_us += hb_pending_.hb_rpc_us;
        if (hb_pending_.hb_rpc_us_max > hb_window_.hb_rpc_us_max) {
            hb_window_.hb_rpc_us_max = hb_pending_.hb_rpc_us_max;
        }
        hb_window_.offload_us += hb_pending_.offload_us;
        if (hb_pending_.offload_us_max > hb_window_.offload_us_max) {
            hb_window_.offload_us_max = hb_pending_.offload_us_max;
        }
        hb_window_.promo_pull_us += hb_pending_.promo_pull_us;
        if (hb_pending_.promo_pull_us_max > hb_window_.promo_pull_us_max) {
            hb_window_.promo_pull_us_max = hb_pending_.promo_pull_us_max;
        }
        hb_window_.promo_pulled += hb_pending_.promo_pulled;
        hb_window_.promo_rounds += hb_pending_.promo_rounds;
        hb_pending_ = HeartbeatPhaseWindow{};
    }
    last_hb_cycle_start_ = hb_cycle_start;
    has_last_hb_cycle_ = true;

    // === STEP 1: Send heartbeat and get offloading decisions ===
    {
        MutexLocker locker(&offloading_mutex_);
        auto heartbeat_result = client_->OffloadObjectHeartbeat(
            enable_offloading_, offloading_objects);
        if (!heartbeat_result) {
            ErrorCode err = heartbeat_result.error();
            if (err == ErrorCode::SEGMENT_NOT_FOUND) {
                // Master lost our LOCAL_DISK segment (likely restarted).
                // Re-register the segment, retry the heartbeat, and
                // trigger async ScanMeta to re-register object metadata.
                LOG(WARNING) << "OffloadObjectHeartbeat returned "
                             << "SEGMENT_NOT_FOUND, attempting to "
                             << "re-register local disk segment and "
                             << "re-register object metadata";
                auto remount_result =
                    client_->MountLocalDiskSegment(enable_offloading_);
                if (remount_result) {
                    heartbeat_result = client_->OffloadObjectHeartbeat(
                        enable_offloading_, offloading_objects);
                    if (!heartbeat_result) {
                        LOG(ERROR) << "Heartbeat failed after re-registration: "
                                   << heartbeat_result.error();
                        return heartbeat_result;
                    }
                    // Master lost all object metadata on restart.
                    // Trigger async ScanMeta to re-register them,
                    // same as what Init() does on startup.
                    if (!rescan_future_.valid()) {
                        LOG(INFO) << "Triggering background metadata rescan "
                                  << "after LOCAL_DISK segment re-registration";
                        metadata_resync_pending_.store(true);
                        rescan_future_ =
                            std::async(std::launch::async, [this]() {
                                auto result = ReRegisterOffloadedObjects();
                                if (!result) {
                                    LOG(ERROR) << "Background metadata rescan "
                                               << "failed: " << result.error();
                                } else {
                                    metadata_resync_pending_.store(false);
                                }
                            });
                    }
                } else {
                    LOG(ERROR) << "Failed to re-register local disk segment: "
                               << remount_result.error();
                    return tl::make_unexpected(remount_result.error());
                }
            } else {
                LOG(ERROR) << "Failed to send heartbeat with error: " << err;
                return heartbeat_result;
            }
        }
    }

    const auto hb_rpc_end = std::chrono::steady_clock::now();
    const int64_t hb_rpc_us =
        std::chrono::duration_cast<std::chrono::microseconds>(hb_rpc_end -
                                                             phase_mark)
            .count();
    phase_mark = hb_rpc_end;

    if (!offloading_objects.empty()) {
        // === STEP 2: Persist offloaded objects (trigger actual data
        // migration) ===
        auto offload_result = OffloadObjects(offloading_objects);
        if (!offload_result) {
            LOG(ERROR) << "Failed to persist objects with error: "
                       << offload_result.error();
            return offload_result;
        }

        VLOG(1) << "Completed heartbeat with offloaded objects count: "
                << offloading_objects.size();
        // Only after the batch was persisted: if the write path failed we fall
        // back to the normal cadence instead of spinning on a broken disk.
        last_heartbeat_had_work_ = true;
    } else {
        ++hb_pending_.empty_heartbeats;
    }
    {
        const auto offload_end = std::chrono::steady_clock::now();
        const int64_t offload_us =
            std::chrono::duration_cast<std::chrono::microseconds>(offload_end -
                                                                 phase_mark)
                .count();
        phase_mark = offload_end;
        hb_pending_.hb_rpc_us += hb_rpc_us;
        if (hb_rpc_us > hb_pending_.hb_rpc_us_max) {
            hb_pending_.hb_rpc_us_max = hb_rpc_us;
        }
        hb_pending_.offload_us += offload_us;
        if (offload_us > hb_pending_.offload_us_max) {
            hb_pending_.offload_us_max = offload_us;
        }
    }

    // Pull any pending L2->L1 promotion work for this client. Execution is
    // delegated to background workers so the heartbeat path stays responsive.
    // Always called, even when offloading_objects is empty, so promotion
    // backlog can drain independently of the offload path.
    (void)ProcessPromotionTasks();
    const auto promo_end = std::chrono::steady_clock::now();
    {
        const int64_t promo_pull_us =
            std::chrono::duration_cast<std::chrono::microseconds>(promo_end -
                                                                 phase_mark)
                .count();
        hb_pending_.promo_pull_us += promo_pull_us;
        if (promo_pull_us > hb_pending_.promo_pull_us_max) {
            hb_pending_.promo_pull_us_max = promo_pull_us;
        }
        hb_pending_.promo_pulled += last_promo_pulled_;
        hb_pending_.promo_rounds += last_promo_rounds_;
        phase_mark = promo_end;
    }

    // [HB-SUM]: one line per ~5s describing the heartbeat loop itself, so the
    // idle part of the cycle can be attributed. `cycle_us` is measured
    // start-to-start across iterations, so it *includes* the fixed
    // sleep(heartbeat_interval_seconds) that sits in the thread loop; and
    // `other_us` is the part not covered by rpc/offload/promo, i.e. that sleep
    // plus [READ-SUM] emission and any early-return path.
    (void)phase_mark;
    {
        const auto hb_cycle_end = std::chrono::steady_clock::now();
        // Note: the cycle length and this heartbeat's phases are committed at
        // the *start* of the next heartbeat (see hb_pending_), because only then
        // is the period they belong to known. Here we only decide whether to
        // emit the accumulated window.
        const int64_t now_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                hb_cycle_end.time_since_epoch())
                .count();
        int64_t last_ms = last_hb_summary_ms_.load(std::memory_order_relaxed);
        if (now_ms - last_ms >= kHbSummaryIntervalMs &&
            last_hb_summary_ms_.compare_exchange_strong(
                last_ms, now_ms, std::memory_order_relaxed)) {
            const auto& w = hb_window_;
            const int64_t n = w.cycles > 0 ? w.cycles : 1;
            LOG(INFO) << "[HB-SUM] n=" << w.cycles
                      << " empty=" << w.empty_heartbeats
                      << " cycle_us_avg=" << (w.cycle_us / n)
                      << " cycle_us_max=" << w.cycle_us_max
                      << " rpc_us_avg=" << (w.hb_rpc_us / n)
                      << " rpc_us_max=" << w.hb_rpc_us_max
                      << " offload_us_avg=" << (w.offload_us / n)
                      << " offload_us_max=" << w.offload_us_max
                      << " promo_us_avg=" << (w.promo_pull_us / n)
                      << " promo_us_max=" << w.promo_pull_us_max
                      << " promo_pulled=" << w.promo_pulled
                      << " promo_rounds=" << w.promo_rounds
                      << " other_us_avg="
                      << (std::max<int64_t>(
                              0, w.cycle_us - w.hb_rpc_us - w.offload_us -
                                     w.promo_pull_us) /
                          n)
                      << " hb_interval_s="
                      << config_.heartbeat_interval_seconds;
            hb_window_ = HeartbeatPhaseWindow{};
        }
    }

    // [READ-SUM]: windowed SSD read aggregate, emitted from this single thread so
    // the line order is stable. Replaces the per-bucket read logs (which used to
    // be ~190k lines per 4min window on this pod).
    {
        const int64_t now_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count();
        int64_t last_ms =
            last_read_summary_ms_.load(std::memory_order_relaxed);
        if (now_ms - last_ms >= kReadSummaryIntervalMs &&
            last_read_summary_ms_.compare_exchange_strong(
                last_ms, now_ms, std::memory_order_relaxed)) {
            const auto read_window =
                LogSummaryStats::Instance().TakeReadWindow();
            // Read-path phases: taken on every emission (cheap) so a window
            // with phases but no bucket reads is not silently dropped.
            const auto rp = LogSummaryStats::Instance().TakeReadPhaseWindow();
            if (read_window.calls > 0) {
                const double thr_mb_s =
                    read_window.us_sum > 0
                        ? (static_cast<double>(read_window.bytes) / 1024.0 /
                           1024.0) /
                              (static_cast<double>(read_window.us_sum) / 1e6)
                        : 0.0;
                const double single_key_ratio =
                    read_window.buckets > 0
                        ? static_cast<double>(read_window.single_key_buckets) /
                              static_cast<double>(read_window.buckets)
                        : 0.0;
                LOG(INFO) << "[READ-SUM] window_ms=" << (now_ms - last_ms)
                          << " calls=" << read_window.calls
                          << " keys=" << read_window.keys
                          << " buckets=" << read_window.buckets
                          << " bytes="
                          << byte_size_to_string(
                                 static_cast<uint64_t>(read_window.bytes))
                          << " single_key_bucket_ratio=" << single_key_ratio
                          << " read_us_sum=" << read_window.us_sum
                          << " read_us_max=" << read_window.us_max
                          << " agg_thr_mb_s=" << thr_mb_s
                          // ---- read-path phase breakdown (patch 0017) ----
                          // One store-side Get call = queue (pool wait) +
                          // alloc (dest slices) + lock (shared metadata lock
                          // wait) + plan (metadata copy) + io (open+pread+
                          // merge, the part in read_us_sum). total is the whole
                          // FileStorage::BatchGet. Averages are per call
                          // (rp.calls) for call-level fields and per bucket
                          // (rp.buckets) for bucket-level fields.
                          << " rp_calls=" << rp.calls
                          << " rp_queue_us_avg="
                          << (rp.calls > 0 ? rp.queue_us / rp.calls : 0)
                          << " rp_queue_us_max=" << rp.queue_us_max
                          << " rp_alloc_us_avg="
                          << (rp.calls > 0 ? rp.alloc_us / rp.calls : 0)
                          << " rp_alloc_us_max=" << rp.alloc_us_max
                          << " rp_lock_us_avg="
                          << (rp.calls > 0 ? rp.lock_us / rp.calls : 0)
                          << " rp_lock_us_max=" << rp.lock_us_max
                          << " rp_plan_us_avg="
                          << (rp.calls > 0 ? rp.plan_us / rp.calls : 0)
                          << " rp_plan_us_max=" << rp.plan_us_max
                          << " rp_total_us_avg="
                          << (rp.calls > 0 ? rp.total_us / rp.calls : 0)
                          << " rp_total_us_max=" << rp.total_us_max
                          << " rp_buckets=" << rp.buckets
                          << " rp_open_us_avg="
                          << (rp.buckets > 0 ? rp.open_us / rp.buckets : 0)
                          << " rp_pread_us_avg="
                          << (rp.buckets > 0 ? rp.pread_us / rp.buckets : 0)
                          << " rp_merge_us_avg="
                          << (rp.buckets > 0 ? rp.merge_us / rp.buckets : 0);
            }
        }
    }

    // TODO(eviction): Implement an LRU eviction mechanism to manage local
    // storage capacity.
    return {};
}

tl::expected<void, ErrorCode> FileStorage::ProcessPromotionTasks() {
    if (client_ == nullptr) {
        return tl::make_unexpected(ErrorCode::INVALID_PARAMS);
    }

    last_promo_pulled_ = 0;
    last_promo_rounds_ = 0;
    std::vector<PromotionTaskItem> promotion_objects;
    auto heartbeat_result =
        client_->PromotionObjectHeartbeat(promotion_objects);
    if (!heartbeat_result) {
        // SEGMENT_NOT_FOUND happens between MountLocalDiskSegment and the
        // first heartbeat tick if the master forgets us (e.g. across a master
        // restart): benign no-op until next ReMount.
        if (heartbeat_result.error() == ErrorCode::SEGMENT_NOT_FOUND) {
            return {};
        }
        LOG(WARNING) << "PromotionObjectHeartbeat failed: "
                     << heartbeat_result.error();
        return tl::make_unexpected(heartbeat_result.error());
    }
    if (promotion_objects.empty()) {
        return {};
    }
    last_promo_pulled_ = static_cast<int64_t>(promotion_objects.size());
    last_promo_rounds_ = 1;

    VLOG(1) << "ProcessPromotionTasks pulled " << promotion_objects.size()
            << " promotion candidate(s) from master";

    // No segment preference from the client: let master pick from any
    // DRAM segment.
    const std::vector<std::string> sync_preferred_segments;

    // Preserve pre-worker semantics for tests and pre-Init callers: execute
    // inline. ProcessPromotionTask is the per-key body that was previously
    // inlined here; see it for the failure-path documentation.
    if (!promotion_workers_running_.load()) {
        for (const auto& task : promotion_objects) {
            (void)ProcessPromotionTask(task, sync_preferred_segments);
        }
        last_promo_pulled_ = static_cast<int64_t>(promotion_objects.size());
        last_promo_rounds_ = 1;
        return {};
    }

    // Hand off execution to background workers so the heartbeat thread stays
    // responsive. Keep pulling from the master until the local queue reaches
    // its soft budget, so backlog drain is no longer gated by one
    // PromotionObjectHeartbeat call per client tick.
    size_t queue_depth = 0;
    {
        std::lock_guard<std::mutex> lock(promotion_queue_mutex_);
        queue_depth = promotion_task_queue_.size();
    }

    const size_t worker_count =
        std::max<size_t>(1, config_.promotion_worker_threads);
    const size_t drain_batch_size =
        std::max<size_t>(1, config_.promotion_drain_batch_size);
    size_t remaining_pull_budget = worker_count * drain_batch_size;

    if (config_.promotion_queue_capacity > 0) {
        if (queue_depth >= config_.promotion_queue_capacity) {
            VLOG(1) << "ProcessPromotionTasks skipped master pull because "
                    << "local promotion queue is full: queue_depth="
                    << queue_depth
                    << ", queue_capacity=" << config_.promotion_queue_capacity;
            return {};
        }
        remaining_pull_budget =
            std::min<size_t>(remaining_pull_budget,
                             config_.promotion_queue_capacity - queue_depth);
    }

    size_t pulled_tasks = 0;
    size_t enqueued_tasks = 0;
    size_t released_tasks = 0;
    size_t heartbeat_rounds = 0;
    auto enqueue_batch = [this, &enqueued_tasks,
                          &released_tasks](const auto& tasks) {
        for (const auto& task : tasks) {
            if (EnqueuePromotionTask(task)) {
                ++enqueued_tasks;
            } else {
                ReleasePromotionTask(task.key, task.tenant_id);
                ++released_tasks;
            }
        }
    };

    // The master caps per-heartbeat work via PromotionObjectHeartbeat,
    // returning at most a bounded number of tasks per call so the heartbeat
    // thread stays within the client-liveness window even for large objects.
    // Leftover work stays queued in the master's promotion_objects map and is
    // returned on subsequent heartbeats; we process whatever we received
    // here without a second client-side cap, looping until the soft budget
    // is filled or the master has nothing more to send.
    enqueue_batch(promotion_objects);
    pulled_tasks += promotion_objects.size();
    ++heartbeat_rounds;
    while (pulled_tasks < remaining_pull_budget) {
        std::vector<PromotionTaskItem> next_batch;
        client_->PromotionObjectHeartbeat(next_batch);
        if (next_batch.empty()) break;
        enqueue_batch(next_batch);
        pulled_tasks += next_batch.size();
        ++heartbeat_rounds;
        {
            std::lock_guard<std::mutex> lock(promotion_queue_mutex_);
            if (config_.promotion_queue_capacity > 0 &&
                promotion_task_queue_.size() >=
                    config_.promotion_queue_capacity) {
                break;
            }
        }
    }

    last_promo_pulled_ = static_cast<int64_t>(pulled_tasks);
    last_promo_rounds_ = static_cast<int64_t>(heartbeat_rounds);
    VLOG(1) << "ProcessPromotionTasks pulled " << pulled_tasks
            << " promotion candidate(s) from master in " << heartbeat_rounds
            << " heartbeat round(s), enqueued " << enqueued_tasks
            << ", released " << released_tasks;
    return {};
}

FileStorage::PromotionExecutionResult FileStorage::ProcessPromotionTask(
    const PromotionTaskItem& task,
    const std::vector<std::string>& preferred_segments) {
    PromotionExecutionResult result;
    const auto& key = task.key;
    const auto& tenant_id = task.tenant_id;
    const int64_t size = task.size;
    const auto storage_key = MakeTenantScopedStorageKey(tenant_id, key);

    if (size <= 0) {
        LOG(WARNING) << "Skipping promotion for key=" << key
                     << " with non-positive size=" << size;
        result.terminal_error = ErrorCode::INVALID_PARAMS;
        return result;
    }

    result.alloc_attempted = true;
    auto alloc_result = client_->PromotionAllocStart(
        key, tenant_id, static_cast<uint64_t>(size), preferred_segments);
    if (!alloc_result) {
        // AllocStart failed (typically NO_AVAILABLE_HANDLE under DRAM
        // pressure). No staged buffer to release, but the task entry
        // already claimed a promotion_in_flight_ slot at admission.
        // Notify the master to release it immediately; otherwise the
        // slot stays pinned for the reaper TTL (~10 min default),
        // turning transient DRAM pressure into a sustained outage of
        // promotion_queue_limit_. Notify is idempotent and handles
        // alloc_id == 0 correctly.
        VLOG(1) << "PromotionAllocStart failed for key=" << key
                << ", error=" << alloc_result.error()
                << " (likely no free DRAM); releasing master slot";
        ReleasePromotionTask(key, tenant_id);
        result.notify_failure_attempted = true;
        result.terminal_error = alloc_result.error();
        return result;
    }

    // Every failure path past this point has a master-side staged PROCESSING
    // MEMORY buffer and an incremented in-flight slot. Eagerly notify the
    // master on failure so the buffer is reclaimed and the slot is freed;
    // otherwise transient SSD throttling or RDMA flakes saturate
    // promotion_queue_limit_ for the full reaper TTL.
    // (a) Allocate an O_DIRECT-aligned staging buffer and read the bytes from
    // the local SSD backend into it.
    std::vector<std::string> single_key{storage_key};
    std::vector<int64_t> single_size{size};
    auto allocate_res = AllocateBatch(single_key, single_size);
    if (!allocate_res) {
        LOG(WARNING) << "Promotion: AllocateBatch failed for key=" << key
                     << ", error=" << allocate_res.error();
        ReleasePromotionTask(key, tenant_id);
        result.notify_failure_attempted = true;
        result.terminal_error = allocate_res.error();
        return result;
    }
    auto staging = allocate_res.value();
    auto load_res = BatchLoad(staging->slices);
    if (!load_res) {
        LOG(WARNING) << "Promotion: BatchLoad failed for key=" << key
                     << ", error=" << load_res.error();
        ReleasePromotionTask(key, tenant_id);
        result.notify_failure_attempted = true;
        result.terminal_error = load_res.error();
        return result;
    }

    // (b) TE-write from the staging slice into the freshly-allocated MEMORY
    // replica. Slice ptr may have been bumped by O_DIRECT offset correction
    // in BatchLoad, so re-read it from the slice map.
    result.write_attempted = true;
    auto slice_it = staging->slices.find(storage_key);
    if (slice_it == staging->slices.end()) {
        LOG(WARNING) << "Promotion: staging slice missing for key=" << key;
        ReleasePromotionTask(key, tenant_id);
        result.notify_failure_attempted = true;
        result.terminal_error = ErrorCode::INVALID_KEY;
        return result;
    }
    std::vector<Slice> tx_slices{slice_it->second};
    ErrorCode write_err = client_->PromotionWrite(
        alloc_result.value().memory_descriptor, tx_slices);
    if (write_err != ErrorCode::OK) {
        LOG(WARNING) << "Promotion: TransferWrite failed for key=" << key
                     << ", error=" << write_err;
        ReleasePromotionTask(key, tenant_id);
        result.notify_failure_attempted = true;
        result.terminal_error = write_err;
        return result;
    }

    // (c) Commit. Master flips the PROCESSING replica to COMPLETE and it
    // becomes visible to readers.
    result.notify_success_attempted = true;
    auto notify_res = client_->NotifyPromotionSuccess(key, tenant_id);
    if (!notify_res) {
        // The write landed but the commit failed. We can't retry the commit
        // (the success path is one-shot via alloc_id), and we don't know
        // whether the failure was transient or structural. Release the
        // master-side state so the slot is reusable; the bytes we wrote
        // become stranded under a soon-to-be-erased PROCESSING replica,
        // which is harmless.
        LOG(WARNING) << "Promotion: NotifyPromotionSuccess failed for key="
                     << key << ", error=" << notify_res.error();
        ReleasePromotionTask(key, tenant_id);
        result.notify_failure_attempted = true;
        result.terminal_error = notify_res.error();
        return result;
    }

    result.completed = true;
    VLOG(2) << "Promotion completed for key=" << key << ", size=" << size;
    return result;
}

bool FileStorage::EnqueuePromotionTask(const PromotionTaskItem& task) {
    std::lock_guard<std::mutex> lock(promotion_queue_mutex_);
    if (!promotion_workers_running_.load()) {
        LOG(WARNING) << "Promotion workers are not running, rejecting key="
                     << task.key;
        return false;
    }
    if (config_.promotion_queue_capacity > 0 &&
        promotion_task_queue_.size() >= config_.promotion_queue_capacity) {
        LOG(WARNING) << "Promotion queue full (" << promotion_task_queue_.size()
                     << "), rejecting key=" << task.key;
        return false;
    }
    promotion_task_queue_.push_back(task);
    promotion_queue_cv_.notify_one();
    return true;
}

void FileStorage::ReleasePromotionTask(const std::string& key,
                                       const std::string& tenant_id) {
    auto release = client_->NotifyPromotionFailure(key, tenant_id);
    if (!release) {
        VLOG(1) << "Promotion: NotifyPromotionFailure failed for key=" << key
                << ", error=" << release.error()
                << "; master reaper will reclaim on TTL expiry";
    }
}

void FileStorage::PromotionWorkerThreadFunc() {
    VLOG(1) << "action=promotion_worker_started";
    const std::vector<std::string> preferred_segments;
    const size_t drain_batch_size =
        std::max<size_t>(1, config_.promotion_drain_batch_size);

    while (true) {
        std::vector<PromotionTaskItem> tasks;
        tasks.reserve(drain_batch_size);

        {
            std::unique_lock<std::mutex> lock(promotion_queue_mutex_);
            promotion_queue_cv_.wait(lock, [this]() {
                return !promotion_workers_running_.load() ||
                       !promotion_task_queue_.empty();
            });

            if (!promotion_workers_running_.load() &&
                promotion_task_queue_.empty()) {
                break;
            }

            while (!promotion_task_queue_.empty() &&
                   tasks.size() < drain_batch_size) {
                tasks.push_back(std::move(promotion_task_queue_.front()));
                promotion_task_queue_.pop_front();
            }
        }

        for (const auto& task : tasks) {
            (void)ProcessPromotionTask(task, preferred_segments);
        }
    }

    VLOG(1) << "action=promotion_worker_stopped";
}

tl::expected<void, ErrorCode> FileStorage::BatchLoad(
    std::unordered_map<std::string, Slice>& batch_object) {
    auto start_time = std::chrono::steady_clock::now();
    auto result = storage_backend_->BatchLoad(batch_object);
    auto end_time = std::chrono::steady_clock::now();
    auto elapsed_time = std::chrono::duration_cast<std::chrono::microseconds>(
                            end_time - start_time)
                            .count();
    VLOG(2) << "Time taken for BatchStore: " << elapsed_time
            << "us,with keys count: " << batch_object.size();
    if (!result) {
        LOG(ERROR) << "Batch load object failed,err_code = " << result.error();
    } else if (ssd_metric_) {
        int64_t total_bytes = 0;
        for (const auto& [key, slice] : batch_object) {
            total_bytes += slice.size;
        }
        ssd_metric_->ssd_read_ops.inc(batch_object.size());
        ssd_metric_->ssd_read_bytes.inc(total_bytes);
        ssd_metric_->ssd_read_latency_us.observe(elapsed_time);
        ssd_metric_->ssd_read_latency_summary.observe(elapsed_time);
        ssd_metric_->ssd_total_ops.inc(batch_object.size());
        ssd_metric_->ssd_total_bytes.inc(total_bytes);
        ssd_metric_->ssd_total_latency_us.observe(elapsed_time);
        ssd_metric_->ssd_total_latency_summary.observe(elapsed_time);
    }
    return result;
}

tl::expected<void, ErrorCode> FileStorage::BatchQuerySegmentSlices(
    const std::vector<std::string>& keys, const std::string& tenant_id,
    std::unordered_map<std::string, std::vector<Slice>>& batched_slices) {
    auto batched_query_results = client_->BatchQuery(keys, tenant_id);
    if (batched_query_results.empty()) {
        return {};
    }
    for (size_t i = 0; i < batched_query_results.size(); ++i) {
        if (batched_query_results[i]) {
            for (const auto& descriptor :
                 batched_query_results[i].value().replicas) {
                if (client_->IsReplicaOnLocalMemory(descriptor)) {
                    const auto& memory_descriptor =
                        descriptor.get_memory_descriptor();
                    std::vector<Slice> slices;
                    void* slice_ptr = reinterpret_cast<void*>(
                        memory_descriptor.buffer_descriptor.buffer_address_);
                    slices.emplace_back(Slice{
                        slice_ptr, memory_descriptor.buffer_descriptor.size_});
                    batched_slices.insert({keys[i], std::move(slices)});
                    break;
                }
            }
        }
    }
    return {};
}

tl::expected<void, ErrorCode> FileStorage::RegisterLocalMemory() {
    auto error_code = client_->RegisterLocalMemory(
        client_buffer_allocator_->getBase(), config_.local_buffer_size,
        kWildcardLocation, false, true);
    if (!error_code) {
        LOG(ERROR) << "Failed to register local memory: " << error_code.error();
        return error_code;
    }
    return {};
}

tl::expected<std::shared_ptr<FileStorage::AllocatedBatch>, ErrorCode>
FileStorage::AllocateBatch(const std::vector<std::string>& keys,
                           const std::vector<int64_t>& sizes) {
    if (keys.size() != sizes.size()) {
        LOG(ERROR) << "Mismatched keys and sizes count: keys=" << keys.size()
                   << ", sizes=" << sizes.size();
        return tl::make_unexpected(ErrorCode::INVALID_PARAMS);
    }
    auto result = std::make_shared<AllocatedBatch>();
    result->batch_id = next_batch_id_.fetch_add(1, std::memory_order_relaxed);
    std::chrono::steady_clock::time_point now =
        std::chrono::steady_clock::now();
    auto lease_timeout =
        now + std::chrono::milliseconds(config_.client_buffer_gc_ttl_ms);
    static constexpr size_t kDirectIOAlignment = 4096;

    u_int64_t total_size = 0;
    bool gc_triggered = false;
    for (size_t i = 0; i < keys.size(); ++i) {
        if (sizes[i] < 0 || sizes[i] > config_.local_buffer_size) {
            LOG(ERROR) << "Invalid size for key " << keys[i] << ": " << sizes[i]
                       << " (limit: " << config_.local_buffer_size << ")";
            return tl::make_unexpected(ErrorCode::INVALID_PARAMS);
        }

        // Allocate oversized buffer for O_DIRECT alignment:
        //   +4096 for aligning the ptr to 4096 boundary
        //   +4096 for aligned read tail padding (actual_offset may not be
        //   aligned)
        size_t data_size = static_cast<size_t>(sizes[i]);
        size_t alloc_size =
            align_up(data_size, kDirectIOAlignment) + 2 * kDirectIOAlignment;

        auto alloc_result = client_buffer_allocator_->allocate(alloc_size);
        if (!alloc_result && !gc_triggered) {
            gc_triggered = true;
            {
                MutexLocker locker(&client_buffer_mutex_);
                auto gc_now = std::chrono::steady_clock::now();
                for (auto it = client_buffer_allocated_batches_.begin();
                     it != client_buffer_allocated_batches_.end();) {
                    if (gc_now >= it->second->lease_timeout) {
                        it = client_buffer_allocated_batches_.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
            alloc_result = client_buffer_allocator_->allocate(alloc_size);
        }
        if (!alloc_result) {
            LOG(ERROR) << "Failed to allocate slice buffer, size = "
                       << alloc_size << " (data_size=" << data_size
                       << "), key = " << keys[i];
            return tl::make_unexpected(ErrorCode::BUFFER_OVERFLOW);
        }

        // Align ptr to 4096 boundary for O_DIRECT
        void* raw_ptr = alloc_result->ptr();
        void* aligned_ptr = reinterpret_cast<void*>(
            (reinterpret_cast<uintptr_t>(raw_ptr) + kDirectIOAlignment - 1) &
            ~(kDirectIOAlignment - 1));

        total_size += data_size;
        // Slice records data_size; the buffer behind aligned_ptr is oversized
        // to accommodate aligned reads
        result->slices.emplace(keys[i], Slice{aligned_ptr, data_size});
        // pointers will be adjusted after BatchLoad (offset_in_buffer
        // correction)
        result->pointers.emplace_back(reinterpret_cast<uintptr_t>(aligned_ptr));
        result->handles.emplace_back(std::move(alloc_result.value()));
        result->lease_timeout = lease_timeout;
    }
    result->total_size = total_size;
    return result;
}

void FileStorage::ClientBufferGCThreadFunc() {
    LOG(INFO) << "action=client_buffer_gc_thread_started";
    while (client_buffer_gc_running_) {
        {
            MutexLocker locker(&client_buffer_mutex_);
            if (!client_buffer_allocated_batches_.empty()) {
                auto now = std::chrono::steady_clock::now();
                for (auto it = client_buffer_allocated_batches_.begin();
                     it != client_buffer_allocated_batches_.end();) {
                    if (now >= it->second->lease_timeout) {
                        VLOG(1) << "GC releasing batch_id: " << it->first
                                << " (lease expired)";
                        it = client_buffer_allocated_batches_.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
        }
        std::this_thread::sleep_for(
            std::chrono::seconds(config_.client_buffer_gc_interval_seconds));
    }
    LOG(INFO) << "action=client_buffer_gc_thread_stopped";
}

bool FileStorage::ReleaseBuffer(uint64_t batch_id) {
    MutexLocker locker(&client_buffer_mutex_);
    auto it = client_buffer_allocated_batches_.find(batch_id);
    if (it != client_buffer_allocated_batches_.end()) {
        VLOG(3) << "Releasing buffer for batch_id: " << batch_id
                << " (transfer completed)";
        client_buffer_allocated_batches_.erase(it);
        return true;
    }
    VLOG(1) << "batch_id " << batch_id
            << " not found (may have been GC'd already)";
    return false;
}

tl::expected<void, ErrorCode> FileStorage::ReRegisterOffloadedObjects() {
    LOG(INFO) << "ReRegisterOffloadedObjects: starting ScanMeta to re-register "
              << "offloaded objects with master";
    int total_keys = 0;
    int total_batches = 0;
    int total_failures = 0;
    // Reset the scan iterator so ScanMeta starts from the beginning.
    // BucketStorageBackend uses cursor-based iteration (next_bucket_);
    // after Init() completes the cursor is 0 and HasNext() returns false,
    // which would make ScanMeta skip all buckets.
    storage_backend_->ResetScanIterator();
    LOG(INFO) << "ReRegisterOffloadedObjects: about to call "
                 "storage_backend_->ScanMeta()";
    auto scan_meta_result =
        storage_backend_->ScanMeta(
            [this, &total_keys, &total_batches, &total_failures](
                const std::vector<std::string>& keys,
                std::vector<StorageObjectMetadata>& metadatas) {
                total_batches++;
                total_keys += keys.size();
                for (auto& metadata : metadatas) {
                    metadata.transport_endpoint = local_rpc_addr_;
                }
                auto tasks = BuildOffloadTasksFromStorageKeys(keys, metadatas);
                auto add_object_result =
                    client_->NotifyOffloadSuccess(tasks, metadatas);
                if (!add_object_result) {
                    total_failures++;
                    LOG(ERROR)
                        << "ReRegisterOffloadedObjects: NotifyOffloadSuccess "
                        << "failed for batch " << total_batches << " with "
                        << keys.size()
                        << " keys, error: " << add_object_result.error();
                    return add_object_result.error();
                }
                LOG(INFO) << "ReRegisterOffloadedObjects: NotifyOffloadSuccess "
                          << "succeeded for batch " << total_batches << " with "
                          << keys.size() << " keys";
                return ErrorCode::OK;
            });

    LOG(INFO) << "ReRegisterOffloadedObjects: ScanMeta returned. success="
              << scan_meta_result.has_value();
    if (!scan_meta_result) {
        LOG(ERROR) << "ReRegisterOffloadedObjects: ScanMeta failed: "
                   << scan_meta_result.error();
        return scan_meta_result;
    }
    LOG(INFO) << "ReRegisterOffloadedObjects: completed. "
              << "total_keys=" << total_keys
              << " total_batches=" << total_batches
              << " total_failures=" << total_failures;
    return {};
}

}  // namespace mooncake
