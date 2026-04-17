/*
 * Copyright (C) 2026 Huawei Technologies Co.,Ltd.
 *
 * dstore is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * dstore is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. if not, see <https://www.gnu.org/licenses/>.
 */
#include "ut_buffer/ut_buffer.h"
#include "buffer/dstore_vip_buffer.h"

using namespace DSTORE;

/*
 * VipBuffer unit tests.
 * Uses BufferTest fixture which provides memory context (via DSTORETEST)
 * and fake storage instance with BufMgr and VFS.
 *
 * VipBuffer::Init() allocates 2GB of memory. Tests that require Init()
 * will GTEST_SKIP() if the allocation fails (e.g. limited UT environment).
 */

/* Test 1: Default constructor initializes fields correctly */
TEST_F(BufferTest, VipBufferDefaultConstructor)
{
    VipBuffer vipBuf;

    EXPECT_EQ(vipBuf.GetAllocatedCount(), 0u);
}

/* Test 2: Init succeeds and sets up internal structures */
TEST_F(BufferTest, VipBufferInitSucceeds)
{
    VipBuffer vipBuf;
    RetStatus ret = vipBuf.Init();
    if (ret != DSTORE_SUCC) {
        GTEST_SKIP() << "VipBuffer Init failed (likely insufficient memory for 2GB allocation)";
    }

    EXPECT_TRUE(vipBuf.GetAllocatedCount() == 0u);

    vipBuf.Destroy();
}

/* Test 3: AllocSlot returns valid BufferDesc with non-null block */
TEST_F(BufferTest, VipBufferAllocSlot)
{
    VipBuffer vipBuf;
    RetStatus ret = vipBuf.Init();
    if (ret != DSTORE_SUCC) {
        GTEST_SKIP() << "VipBuffer Init failed";
    }

    BufferDesc* desc = vipBuf.AllocSlot();
    ASSERT_NE(desc, INVALID_BUFFER_DESC);
    ASSERT_NE(desc->bufBlock, nullptr);
    EXPECT_EQ(vipBuf.GetAllocatedCount(), 1u);

    BufferDesc* desc2 = vipBuf.AllocSlot();
    ASSERT_NE(desc2, INVALID_BUFFER_DESC);
    EXPECT_NE(desc, desc2);
    EXPECT_EQ(vipBuf.GetAllocatedCount(), 2u);

    vipBuf.Destroy();
}

/* Test 4: HashTable insert and lookup */
TEST_F(BufferTest, VipBufferHashTableInsertLookup)
{
    VipBuffer vipBuf;
    RetStatus ret = vipBuf.Init();
    if (ret != DSTORE_SUCC) {
        GTEST_SKIP() << "VipBuffer Init failed";
    }

    BufferDesc* desc = vipBuf.AllocSlot();
    ASSERT_NE(desc, INVALID_BUFFER_DESC);

    PageId testPageId = {FAKE_FILES[0].file_id, 100};
    bool inserted = vipBuf.HashTableInsertCAS(testPageId, desc);
    EXPECT_TRUE(inserted);

    /* Lookup should find the inserted entry */
    BufferDesc* found = vipBuf.HashTableLookup(testPageId);
    EXPECT_EQ(found, desc);

    /* Non-existent page should return nullptr */
    PageId notExistPageId = {9999, 9999};
    BufferDesc* notFound = vipBuf.HashTableLookup(notExistPageId);
    EXPECT_EQ(notFound, nullptr);

    vipBuf.Destroy();
}

/* Test 5: HashTable CAS prevents duplicate insert */
TEST_F(BufferTest, VipBufferHashTableCASDuplicate)
{
    VipBuffer vipBuf;
    RetStatus ret = vipBuf.Init();
    if (ret != DSTORE_SUCC) {
        GTEST_SKIP() << "VipBuffer Init failed";
    }

    BufferDesc* desc1 = vipBuf.AllocSlot();
    BufferDesc* desc2 = vipBuf.AllocSlot();
    ASSERT_NE(desc1, INVALID_BUFFER_DESC);
    ASSERT_NE(desc2, INVALID_BUFFER_DESC);

    PageId testPageId = {FAKE_FILES[0].file_id, 100};

    bool insert1 = vipBuf.HashTableInsertCAS(testPageId, desc1);
    EXPECT_TRUE(insert1);

    /* Second insert for same key should fail */
    bool insert2 = vipBuf.HashTableInsertCAS(testPageId, desc2);
    EXPECT_FALSE(insert2);

    /* Lookup should still return the first inserted desc */
    BufferDesc* found = vipBuf.HashTableLookup(testPageId);
    EXPECT_EQ(found, desc1);

    vipBuf.Destroy();
}

/* Test 6: IsVipBufferDesc correctly identifies VIP and non-VIP descriptors */
TEST_F(BufferTest, VipBufferIsVipBufferDesc)
{
    VipBuffer vipBuf;
    RetStatus ret = vipBuf.Init();
    if (ret != DSTORE_SUCC) {
        GTEST_SKIP() << "VipBuffer Init failed";
    }

    BufferDesc* desc = vipBuf.AllocSlot();
    ASSERT_NE(desc, INVALID_BUFFER_DESC);

    /* A VIP-allocated descriptor should be recognized */
    EXPECT_TRUE(vipBuf.IsVipBufferDesc(desc));

    /* nullptr should not be recognized */
    EXPECT_FALSE(vipBuf.IsVipBufferDesc(nullptr));

    /* INVALID_BUFFER_DESC should not be recognized */
    EXPECT_FALSE(vipBuf.IsVipBufferDesc(INVALID_BUFFER_DESC));

    vipBuf.Destroy();
}

/* Test 7: Destroy cleans up and IsVipBufferDesc no longer matches old pointers */
TEST_F(BufferTest, VipBufferDestroy)
{
    VipBuffer vipBuf;
    RetStatus ret = vipBuf.Init();
    if (ret != DSTORE_SUCC) {
        GTEST_SKIP() << "VipBuffer Init failed";
    }

    BufferDesc* desc = vipBuf.AllocSlot();
    ASSERT_NE(desc, INVALID_BUFFER_DESC);
    EXPECT_TRUE(vipBuf.IsVipBufferDesc(desc));

    vipBuf.Destroy();

    /* After destroy, the old pointer should no longer be recognized */
    EXPECT_FALSE(vipBuf.IsVipBufferDesc(desc));
}
