/**
 * @file test_shared_memory_stress.cpp
 * @brief 共有メモリ 3 フェーズ確保・8 スレッド並列ストレス・正本正規化・0 次元テンソル検証です。
 */
#include "vivarium/shared_memory.hpp"

#include <atomic>
#include <gtest/gtest.h>
#include <thread>
#include <vector>

TEST(SharedMemoryStressTest, ZeroByteLeaseCountsQuotaAndZeroDimScalarHasElemSize) {
    vivarium::SharedMemoryManager shm(2, 0, 0, "", "test-0d");
    auto b1 = shm.alloc_blob(0, false, /*owner_session_id=*/1);
    auto b2 = shm.alloc_blob(0, false, /*owner_session_id=*/1);
    EXPECT_EQ(b1.descriptor().byte_length, 0);
    EXPECT_EQ(b2.descriptor().byte_length, 0);
    EXPECT_THROW((void)shm.alloc_blob(0, false, /*owner_session_id=*/1), vivarium::RpcException);

    // 0 次元スカラー float32 は 4 バイト確保される。
    auto scalar = shm.alloc_tensor<float>({}, false, /*owner_session_id=*/0);
    EXPECT_EQ(scalar.descriptor().blob.byte_length, 4);
    scalar.span()[0] = 42.5f;
    EXPECT_FLOAT_EQ(scalar.read_only_span()[0], 42.5f);

    shm.release_session_leases(1);
    b1.close();
    b2.close();
    EXPECT_EQ(shm.active_lease_count(), 1u);
    EXPECT_TRUE(shm.release_lease(scalar.descriptor().blob.lease_id));
    scalar.close();
    EXPECT_EQ(shm.active_lease_count(), 0u);
    EXPECT_EQ(shm.total_allocated_bytes(), 0);
}

TEST(SharedMemoryStressTest, PinBlobNormalizesForgedDescriptorAndPreventsReadOnlyDowngrade) {
    vivarium::SharedMemoryManager shm(16, 0, 0, "", "test-norm");
    auto owned = shm.alloc_blob(64, /*client_read_only=*/true, /*owner_session_id=*/0);
    vivarium::BlobRef forged = owned.descriptor();
    forged.map_kind = "evil";
    forged.map_path = "/etc/passwd";
    forged.read_only = false; // 格下げ試行

    auto pinned = shm.pin_blob(forged);
    EXPECT_TRUE(pinned.descriptor().read_only);
    EXPECT_NE(pinned.descriptor().map_path, "/etc/passwd");
    EXPECT_THROW((void)pinned.span(), vivarium::RpcException);

    pinned.close();
    EXPECT_TRUE(shm.release_lease(owned.descriptor().lease_id));
    owned.close();
    EXPECT_EQ(shm.active_lease_count(), 0u);
}

TEST(SharedMemoryStressTest, EightWorkerRandomizedAllocPinAndDisconnectHasZeroLeaks) {
    vivarium::SharedMemoryManager shm(0, 0, 0, "", "test-stress");
    std::atomic<std::uint64_t> next_sid{1};
    std::vector<std::thread> workers;
    for (int w = 0; w < 8; ++w) {
        workers.emplace_back([&]() {
            for (int iter = 0; iter < 50; ++iter) {
                const std::uint64_t sid = next_sid.fetch_add(1);
                try {
                    const std::int64_t shape[2] = {4, 4};
                    auto t = shm.alloc_tensor<float>(shape, false, sid);
                    t.span()[0] = static_cast<float>(sid);
                    auto pinned = shm.pin_tensor<float>(t.descriptor());
                    EXPECT_FLOAT_EQ(pinned.read_only_span()[0], static_cast<float>(sid));
                    shm.release_session_leases(sid);
                    // 切断後でもピン留めビューは破棄まで有効（UAF なし）。
                    EXPECT_FLOAT_EQ(pinned.read_only_span()[0], static_cast<float>(sid));
                } catch (const vivarium::RpcException&) {
                }
            }
        });
    }
    for (auto& t : workers)
        t.join();
    EXPECT_EQ(shm.active_lease_count(), 0u);
    EXPECT_EQ(shm.total_allocated_bytes(), 0);
}
