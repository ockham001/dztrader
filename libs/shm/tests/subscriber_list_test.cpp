#include "test_fixture.h"

#include <atomic>
#include <chrono>
#include <dztrader/shm/channel_meta.h>
#include <dztrader/shm/common.h>
#include <dztrader/shm/named_semaphore.h>
#include <dztrader/shm/subscriber_list.h>
#include <gtest/gtest.h>
#include <thread>
#include <utility>

using dztrader::shm::ChannelConfig;
using dztrader::shm::ChannelMeta;
using dztrader::shm::NamedSemaphore;
using dztrader::shm::SubscriberList;
using dztrader::shm::test::cleanup_channel;
using dztrader::shm::test::MB;

class SubscriberListTest : public dztrader::shm::test::ShmTestBase {
protected:
    [[nodiscard]] std::string channel_prefix() const override { return "dz_test_sublist"; }

    void TearDown() override {
        cleanup_channel(
            channel_name_, shm_dir_,
            {channel_name_ + ".sync1", channel_name_ + ".sync2", channel_name_ + ".notify",
             channel_name_ + ".first", channel_name_ + ".second", channel_name_ + ".old",
             channel_name_ + ".new", channel_name_ + ".late", channel_name_ + ".move"});
    }

    ChannelConfig make_config() {
        return ChannelConfig{
            .channel_name = channel_name_,
            .shm_dir = shm_dir_,
            .meta_file_size = 4 * MB,
            .page_size = 1 * MB,
            .lock_memory = false,
            .prefetch_memory = false,
        };
    }
};

TEST_F(SubscriberListTest, SyncFromChannelMetaNotifiesRegisteredReaders) {
    auto meta = std::make_shared<ChannelMeta>(ChannelMeta::open_or_create(make_config()));
    const auto sync1_name = channel_name_ + ".sync1";
    const auto sync2_name = channel_name_ + ".sync2";
    (void)meta->add_reader(sync1_name, /*pid=*/0);
    (void)meta->add_reader(sync2_name, /*pid=*/0);

    SubscriberList list;
    ASSERT_TRUE(list.sync_from_channel_meta(*meta));
    list.notify_all();

    NamedSemaphore sem1(sync1_name);
    NamedSemaphore sem2(sync2_name);
    EXPECT_TRUE(sem1.wait_for(1000));
    EXPECT_TRUE(sem2.wait_for(1000));
}

TEST_F(SubscriberListTest, SyncFromChannelMetaEmptyThenPicksUpLateReader) {
    auto meta = std::make_shared<ChannelMeta>(ChannelMeta::open_or_create(make_config()));

    SubscriberList list;
    ASSERT_TRUE(list.sync_from_channel_meta(*meta));

    const auto late_name = channel_name_ + ".late";
    (void)meta->add_reader(late_name, /*pid=*/0);
    list.notify_all();
    NamedSemaphore late(late_name);
    EXPECT_FALSE(late.wait_for(0));

    ASSERT_TRUE(list.sync_from_channel_meta(*meta));
    list.notify_all();
    EXPECT_TRUE(late.wait_for(1000));
}

TEST_F(SubscriberListTest, NotifyAllWakesSubscribers) {
    auto meta = std::make_shared<ChannelMeta>(ChannelMeta::open_or_create(make_config()));
    const auto notify_name = channel_name_ + ".notify";
    (void)meta->add_reader(notify_name, /*pid=*/0);

    SubscriberList list;
    ASSERT_TRUE(list.sync_from_channel_meta(*meta));

    NamedSemaphore sem(notify_name);
    std::atomic<bool> woke{false};
    std::thread waiter([&] { woke.store(sem.wait_for(5000)); });

    list.notify_all();

    waiter.join();
    EXPECT_TRUE(woke.load());
}

TEST_F(SubscriberListTest, MoveConstructionPreservesSubscribers) {
    auto meta = std::make_shared<ChannelMeta>(ChannelMeta::open_or_create(make_config()));
    const auto move_name = channel_name_ + ".move";
    (void)meta->add_reader(move_name, /*pid=*/0);

    SubscriberList list1;
    ASSERT_TRUE(list1.sync_from_channel_meta(*meta));

    SubscriberList list2 = std::move(list1);
    list2.notify_all();

    NamedSemaphore sem(move_name);
    EXPECT_TRUE(sem.wait_for(1000));
}

TEST_F(SubscriberListTest, ReSyncUpdatesSubscribers) {
    auto meta = std::make_shared<ChannelMeta>(ChannelMeta::open_or_create(make_config()));
    const auto first_name = channel_name_ + ".first";
    const auto second_name = channel_name_ + ".second";
    (void)meta->add_reader(first_name, /*pid=*/0);

    SubscriberList list;
    ASSERT_TRUE(list.sync_from_channel_meta(*meta));

    (void)meta->add_reader(second_name, /*pid=*/0);
    ASSERT_TRUE(list.sync_from_channel_meta(*meta));

    list.notify_all();
    NamedSemaphore first(first_name);
    NamedSemaphore second(second_name);
    EXPECT_TRUE(first.wait_for(1000));
    EXPECT_TRUE(second.wait_for(1000));

    meta->remove_reader(first_name);
    ASSERT_TRUE(list.sync_from_channel_meta(*meta));
    list.notify_all();
    EXPECT_FALSE(first.wait_for(0));
    EXPECT_TRUE(second.wait_for(1000));
}

TEST_F(SubscriberListTest, SyncAfterClearPicksUpNewSubscribers) {
    auto meta = std::make_shared<ChannelMeta>(ChannelMeta::open_or_create(make_config()));
    const auto old_name = channel_name_ + ".old";
    const auto new_name = channel_name_ + ".new";
    (void)meta->add_reader(old_name, /*pid=*/0);

    SubscriberList list;
    ASSERT_TRUE(list.sync_from_channel_meta(*meta));

    meta->clear_readers();
    (void)meta->add_reader(new_name, /*pid=*/0);
    ASSERT_TRUE(list.sync_from_channel_meta(*meta));

    list.notify_all();
    NamedSemaphore old_sem(old_name);
    NamedSemaphore new_sem(new_name);
    EXPECT_FALSE(old_sem.wait_for(0));
    EXPECT_TRUE(new_sem.wait_for(1000));
}
