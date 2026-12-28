#include "master_service.h"

#include <glog/logging.h>
#include <gtest/gtest.h>

namespace mooncake::test {

class MasterServiceExpiredReplicaReadTest : public ::testing::Test {
   protected:
    void SetUp() override {
        google::InitGoogleLogging("MasterServiceExpiredReplicaReadTest");
        FLAGS_logtostderr = true;
    }

    void TearDown() override { google::ShutdownGoogleLogging(); }

    static constexpr size_t kSegmentBase = 0x300000000;
    static constexpr size_t kSegmentSize = 16 * 1024 * 1024;
    static constexpr const char* kDefaultTenant = "default";
};

TEST_F(MasterServiceExpiredReplicaReadTest,
       GetReplicaListSkipsExpiredMemoryReplicaWhenHealthyReplicaRemains) {
    MasterService service(MasterServiceConfig::builder().build());

    Segment seg_a;
    seg_a.id = generate_uuid();
    seg_a.name = "segment_a";
    seg_a.base = kSegmentBase;
    seg_a.size = kSegmentSize;
    seg_a.te_endpoint = "10.0.0.1:15000";
    const UUID client_a = generate_uuid();
    ASSERT_TRUE(service.MountSegment(seg_a, client_a).has_value());

    Segment seg_b;
    seg_b.id = generate_uuid();
    seg_b.name = "segment_b";
    seg_b.base = kSegmentBase + kSegmentSize;
    seg_b.size = kSegmentSize;
    seg_b.te_endpoint = "10.0.0.2:15000";
    const UUID client_b = generate_uuid();
    ASSERT_TRUE(service.MountSegment(seg_b, client_b).has_value());

    ReplicateConfig config;
    config.replica_num = 2;
    const std::string key = "multi_replica_key";
    ASSERT_TRUE(service.PutStart(client_a, key, kDefaultTenant, 1024, config)
                    .has_value());
    ASSERT_TRUE(
        service.PutEnd(client_a, key, kDefaultTenant, ReplicaType::MEMORY)
            .has_value());

    // Simulate store A going away before ClearInvalidHandles sweeps the shard.
    size_t metrics_dec_capacity = 0;
    {
        auto segment_access = service.segment_manager_.getSegmentAccess();
        ASSERT_EQ(segment_access.PrepareUnmountSegment(seg_a.id,
                                                       metrics_dec_capacity),
                  ErrorCode::OK);
    }

    auto single_res = service.GetReplicaList(key, kDefaultTenant);
    ASSERT_TRUE(single_res.has_value());
    ASSERT_EQ(single_res->replicas.size(), 1u);
    ASSERT_TRUE(single_res->replicas[0].is_memory_replica());
    EXPECT_EQ(single_res->replicas[0]
                  .get_memory_descriptor()
                  .buffer_descriptor.transport_endpoint_,
              seg_b.te_endpoint);

    auto batch_res = service.BatchGetReplicaList({key}, kDefaultTenant);
    ASSERT_EQ(batch_res.size(), 1u);
    ASSERT_TRUE(batch_res[0].has_value());
    ASSERT_EQ(batch_res[0]->replicas.size(), 1u);
    EXPECT_EQ(batch_res[0]
                  ->replicas[0]
                  .get_memory_descriptor()
                  .buffer_descriptor.transport_endpoint_,
              seg_b.te_endpoint);
}

TEST_F(MasterServiceExpiredReplicaReadTest,
       GetReplicaListReturnsObjectNotFoundWhenAllReplicasExpire) {
    MasterService service(MasterServiceConfig::builder().build());

    Segment seg_a;
    seg_a.id = generate_uuid();
    seg_a.name = "segment_only";
    seg_a.base = kSegmentBase;
    seg_a.size = kSegmentSize;
    seg_a.te_endpoint = "10.0.0.1:15000";
    const UUID client_a = generate_uuid();
    ASSERT_TRUE(service.MountSegment(seg_a, client_a).has_value());

    ReplicateConfig config;
    config.replica_num = 1;
    config.preferred_segment = seg_a.name;
    const std::string key = "single_replica_key";
    ASSERT_TRUE(service.PutStart(client_a, key, kDefaultTenant, 1024, config)
                    .has_value());
    ASSERT_TRUE(
        service.PutEnd(client_a, key, kDefaultTenant, ReplicaType::MEMORY)
            .has_value());

    size_t metrics_dec_capacity = 0;
    {
        auto segment_access = service.segment_manager_.getSegmentAccess();
        ASSERT_EQ(segment_access.PrepareUnmountSegment(seg_a.id,
                                                       metrics_dec_capacity),
                  ErrorCode::OK);
    }

    auto single_res = service.GetReplicaList(key, kDefaultTenant);
    ASSERT_FALSE(single_res.has_value());
    EXPECT_EQ(single_res.error(), ErrorCode::OBJECT_NOT_FOUND);

    auto batch_res = service.BatchGetReplicaList({key}, kDefaultTenant);
    ASSERT_EQ(batch_res.size(), 1u);
    ASSERT_FALSE(batch_res[0].has_value());
    EXPECT_EQ(batch_res[0].error(), ErrorCode::OBJECT_NOT_FOUND);
}

}  // namespace mooncake::test
