// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <cstdint>
#include <ctime> // std::time()
#include <optional>
#include <string>
#include <string_view>
#include <utility> // std::move()
#include <vector>

#include <fmt/format.h>

#include <gtest/gtest.h>

#include <libtransmission/file-utils.h> // tr_file_save()
#include <libtransmission/file.h>
#include <libtransmission/quark.h>
#include <libtransmission/types.h>
#include <libtransmission/variant.h>

#include "libtransmission-app/notices.h"
#include "libtransmission-app/session.h"
#include "libtransmission-app/torrent-list.h"

#include "mock-rpc-session-test.h"
#include "test-fixtures.h"
#include "torrent-get-helpers.h"

namespace
{

using namespace std::literals;
using tr::app::Notice;
using tr::app::Session;
using tr::app::TorrentList;

// a torrent's info hash: its id, repeated
[[nodiscard]] std::string hash_of(tr_torrent_id_t const id)
{
    return std::string(40U, static_cast<char>('0' + id));
}

// a complete torrent with metadata, named `name`, whose data is in `dir`
[[nodiscard]] tr_variant::Map done_row(
    tr_torrent_id_t const id,
    std::string_view const name,
    std::string_view const dir,
    bool const is_folder)
{
    return make_row(
        id,
        kv(TR_KEY_name, name),
        kv(TR_KEY_hash_string, hash_of(id)),
        kv(TR_KEY_current_dir, dir),
        kv(TR_KEY_is_folder, is_folder),
        kv(TR_KEY_left_until_done, 0),
        kv(TR_KEY_metadata_percent_complete, 1.0));
}

class AppNoticesTest
    : public SandboxedTest
    , public SessionUnderTest<TypedSession>
{
protected:
    void SetUp() override
    {
        session_.set_session_type(Session::Type::Local);
        prefs_.set(TR_KEY_torrent_added_notification_enabled, true);
        prefs_.set(TR_KEY_torrent_complete_notification_enabled, true);
        prefs_.set(TR_KEY_torrent_complete_sound_enabled, true);
        session_.torrents().update(
            make_args(make_list(
                done_row(1, "bravo"sv, sandbox_dir(), true),
                done_row(2, "alpha.iso"sv, sandbox_dir(), false),
                done_row(3, "charlie"sv, sandbox_dir(), true))),
            TorrentList::Coverage::Complete,
            std::time(nullptr));
    }

    [[nodiscard]] std::vector<Notice> added(TorrentList::Ids ids) const
    {
        auto changes = TorrentList::Changes{};
        changes.added = std::move(ids);
        return tr::app::notices(session_, prefs_, changes);
    }

    [[nodiscard]] std::vector<Notice> completed(TorrentList::Ids ids) const
    {
        auto changes = TorrentList::Changes{};
        changes.completed = std::move(ids);
        return tr::app::notices(session_, prefs_, changes);
    }
};

} // namespace

TEST_F(AppNoticesTest, eachAddedTorrentGetsANoticeThatOffersToStartIt)
{
    auto const notices = added({ 1, 2 });
    ASSERT_EQ(2U, std::size(notices));

    EXPECT_EQ(Notice::Kind::Added, notices[0].kind);
    EXPECT_EQ((std::vector{ "bravo"s }), notices[0].names);
    EXPECT_EQ(Notice::Action::StartNow, notices[0].action);
    EXPECT_EQ(fmt::format("start-now {:s}", hash_of(1)), notices[0].action_key);
    EXPECT_FALSE(notices[0].sound);

    EXPECT_EQ((std::vector{ "alpha.iso"s }), notices[1].names);
}

TEST_F(AppNoticesTest, torrentsThatCompleteTogetherGetOneNotice)
{
    auto const notices = completed({ 1, 2, 3 });
    ASSERT_EQ(1U, std::size(notices));

    auto const& notice = notices.front();
    EXPECT_EQ(Notice::Kind::Completed, notice.kind);
    EXPECT_EQ((std::vector{ "alpha.iso"s, "bravo"s, "charlie"s }), notice.names);
    EXPECT_EQ(Notice::Action::None, notice.action);
    EXPECT_EQ(""s, notice.action_key);
    EXPECT_TRUE(notice.sound);
}

TEST_F(AppNoticesTest, aCompletedTorrentAloneOffersToOpenIt)
{
    // a folder or a single file alike
    for (auto const id : { 1, 2 }) {
        auto const notices = completed({ id });
        ASSERT_EQ(1U, std::size(notices));
        EXPECT_EQ(Notice::Action::Open, notices.front().action) << id;
        EXPECT_EQ(fmt::format("open {:s}", hash_of(id)), notices.front().action_key);
    }

    // several torrents' notice offers nothing
    EXPECT_EQ(Notice::Action::None, completed({ 1, 2 }).front().action);

    // only a session on this machine has files to open
    session_.set_session_type(Session::Type::Remote);
    auto const notices = completed({ 2 });
    ASSERT_EQ(1U, std::size(notices));
    EXPECT_EQ(Notice::Action::None, notices.front().action);
}

TEST_F(AppNoticesTest, followsThePrefs)
{
    prefs_.set(TR_KEY_torrent_added_notification_enabled, false);
    EXPECT_TRUE(std::empty(added({ 1 })));
    EXPECT_EQ(1U, std::size(completed({ 1 })));

    prefs_.set(TR_KEY_torrent_complete_sound_enabled, false);
    EXPECT_FALSE(completed({ 1 }).front().sound);

    prefs_.set(TR_KEY_torrent_complete_notification_enabled, false);
    EXPECT_TRUE(std::empty(completed({ 1 })));
}

TEST_F(AppNoticesTest, skipsTorrentsThatAreNoLongerListed)
{
    EXPECT_TRUE(std::empty(added({ 9 })));
    EXPECT_TRUE(std::empty(completed({ 9 })));

    // the only completed torrent still listed is alone
    auto const notices = completed({ 2, 9 });
    ASSERT_EQ(1U, std::size(notices));
    EXPECT_EQ((std::vector{ "alpha.iso"s }), notices.front().names);
    EXPECT_EQ(Notice::Action::Open, notices.front().action);
}

TEST_F(AppNoticesTest, openGivesThePathOfTheTorrentItNames)
{
    ASSERT_TRUE(tr_sys_dir_create(fmt::format("{:s}/bravo", sandbox_dir()), TR_SYS_DIR_CREATE_PARENTS, 0777));
    ASSERT_TRUE(tr_file_save(fmt::format("{:s}/alpha.iso", sandbox_dir()), "data"sv));

    EXPECT_EQ(
        fmt::format("{:s}/bravo", sandbox_dir()),
        tr::app::run_notice_action(session_, completed({ 1 }).front().action_key));
    EXPECT_EQ(
        fmt::format("{:s}/alpha.iso", sandbox_dir()),
        tr::app::run_notice_action(session_, completed({ 2 }).front().action_key));
}

// e.g. after a daemon restarted and numbered its torrents anew
TEST_F(AppNoticesTest, anActionDoesNothingOnceItsTorrentIsGone)
{
    auto const key = completed({ 1 }).front().action_key;

    // another torrent takes over the id, in the list the Session fetches anew
    session_.torrents().clear();
    session_.torrents().update(
        make_args(make_list(make_row(1, kv(TR_KEY_name, "delta"sv), kv(TR_KEY_hash_string, hash_of(4))))),
        TorrentList::Coverage::Complete,
        std::time(nullptr));
    EXPECT_EQ(std::nullopt, tr::app::run_notice_action(session_, key));

    for (
        auto const garbage :
        { ""sv, "open"sv, "open nothex"sv, "launch-missiles 1111111111111111111111111111111111111111"sv }) {
        EXPECT_EQ(std::nullopt, tr::app::run_notice_action(session_, garbage)) << garbage;
    }
}

namespace
{

class AppNoticeActionTest : public MockRpcSessionTest
{
};

} // namespace

TEST_F(AppNoticeActionTest, startNowStartsTheTorrentItNames)
{
    session_.torrents().update(
        make_args(make_list(make_row(5, kv(TR_KEY_name, "echo"sv), kv(TR_KEY_hash_string, hash_of(5))))),
        TorrentList::Coverage::Complete,
        std::time(nullptr));
    connect();

    auto changes = TorrentList::Changes{};
    changes.added = { 5 };
    auto const notices = tr::app::notices(session_, prefs_, changes);
    ASSERT_EQ(1U, std::size(notices));

    EXPECT_EQ(std::nullopt, tr::app::run_notice_action(session_, notices.front().action_key));
    auto const requests = take_requests(1U);
    ASSERT_FALSE(std::empty(requests));
    EXPECT_EQ("torrent_start_now", requests.front().method);
    EXPECT_EQ((std::vector<tr_torrent_id_t>{ 5 }), requests.front().ids);
}

TEST(AppNoticeServiceTest, readsTheCapabilitiesItUses)
{
    auto service = tr::app::NoticeService{};
    for (auto const capability : { "body"sv, "persistence"sv, "sound"sv }) {
        service.add_capability(capability);
    }
    EXPECT_FALSE(service.actions);
    EXPECT_FALSE(service.body_markup);

    service.add_capability("actions"sv);
    service.add_capability("body-markup"sv);
    EXPECT_TRUE(service.actions);
    EXPECT_TRUE(service.body_markup);
}

TEST(AppNoticeServiceTest, offersAnActionOnlyIfTheServiceShowsActions)
{
    auto notice = Notice{};
    notice.action = Notice::Action::Open;

    auto service = tr::app::NoticeService{};
    EXPECT_FALSE(service.offers_action(notice));

    service.actions = true;
    EXPECT_TRUE(service.offers_action(notice));

    notice.action = Notice::Action::None;
    EXPECT_FALSE(service.offers_action(notice));
}

TEST(AppNoticeServiceTest, bodyListsTheNamesAndEscapesThemForMarkup)
{
    auto notice = Notice{};
    notice.names = { "Tom & Jerry <1940>"s, "plain"s };

    auto service = tr::app::NoticeService{};
    EXPECT_EQ("Tom & Jerry <1940>\nplain"s, service.body(notice));

    service.body_markup = true;
    EXPECT_EQ("Tom &amp; Jerry &lt;1940&gt;\nplain"s, service.body(notice));
}
