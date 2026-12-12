// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <bit> // std::countr_zero()
#include <chrono>
#include <cstdint>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <sigslot/signal.hpp>

#include "libtransmission/announce-list.h"
#include "libtransmission/error.h"
#include "libtransmission/makemeta.h"
#include "libtransmission/timer.h"
#include "libtransmission/values.h"

namespace tr::app
{

class Prefs;
class Session;

// One .torrent made from local data, as a client's New Torrent dialog makes it: planned from the file
// or folder the user picks, then hashed in a worker thread and saved once the user confirms their choices.
// The data and the .torrent stay on this machine, whichever session the client drives.
class TorrentCreator
{
public:
    // The piece sizes a client offers, as powers of two: 16 KiB to 256 MiB.
    static constexpr int MinPieceSizeExponent = 14;
    static constexpr int MaxPieceSizeExponent = 28;

    // how often a run's progress is polled while it hashes
    static constexpr auto PollInterval = std::chrono::milliseconds{ 100 };

    // What the user chose besides the source and the piece size. An empty comment or source is left out.
    struct Choices {
        std::string destination_dir; // where the .torrent goes
        std::string trackers; // as `tr_announce_list::parse()` takes them
        std::string comment;
        std::string source;
        bool is_private = false;
    };

    struct Progress {
        enum class State : uint8_t {
            Idle,
            Hashing,
            Saved,
            Failed,
        };

        State state = State::Idle;
        tr::Values::Percent percent; // of the pieces hashed; 100% once hashing ends
        uint64_t bytes_hashed = 0U;
        tr_error error; // if `Failed`: from hashing, `ECANCELED`, or from saving
    };

    // what a torrent shares: one file, or a folder and the files under it
    enum class DataKind : uint8_t {
        File,
        Folder,
    };

    // What `path`, e.g. one dropped on a New Torrent dialog, would share:
    // nothing unless it is a regular file or a folder.
    [[nodiscard]] static std::optional<DataKind> data_kind(std::string_view path);

    // The folder a New Torrent dialog offers for the .torrent: the one the last `start()` used, while it
    // is still a folder; else `desktop_dir`, the toolkit's Desktop folder, if it is one; else the home folder.
    [[nodiscard]] static std::string destination_dir(Prefs const& prefs, std::string_view desktop_dir);

    // Plans a torrent of `top`, the file or folder to share: its files, and a default piece size.
    // `timer_maker` must outlive this object.
    TorrentCreator(std::string_view top, tr::TimerMaker& timer_maker);
    TorrentCreator(TorrentCreator&&) = delete;
    TorrentCreator(TorrentCreator const&) = delete;
    TorrentCreator& operator=(TorrentCreator&&) = delete;
    TorrentCreator& operator=(TorrentCreator const&) = delete;
    ~TorrentCreator(); // cancels a run that is still hashing

    // the planned torrent: its name, files and pieces
    [[nodiscard]] constexpr tr_metainfo_builder const& builder() const noexcept
    {
        return builder_;
    }

    [[nodiscard]] constexpr int piece_size_exponent() const noexcept
    {
        // piece sizes are powers of two
        return std::countr_zero(builder_.piece_size());
    }

    // Sets the piece size (`exponent` is clamped to the offered range).
    // Changing it cancels a run that is still hashing, and clears a saved run back to `Idle`.
    void set_piece_size_exponent(int exponent);

    // Applies `choices` and starts hashing, cancelling any run that is still hashing.
    // Starts nothing if a line of `choices.trackers` can't be taken, and returns that line.
    // Otherwise `prefs` keeps `choices.destination_dir` for the next dialog's `destination_dir()`,
    // and the run saves the .torrent as `<name>.torrent` in `choices.destination_dir` once hashing ends.
    [[nodiscard]] std::optional<tr_announce_list::ParseError> start(Choices const& choices, Prefs& prefs);

    [[nodiscard]] constexpr Progress const& progress() const noexcept
    {
        return progress_;
    }

    // Stops a run that is still hashing: it saves nothing, and its progress ends in `Failed` with `ECANCELED`.
    void cancel() noexcept;

    // Whether a New Torrent dialog closes when the user dismisses this run's progress: the run saved
    // its .torrent. After a failed or cancelled run, the dialog stays open to try again.
    [[nodiscard]] constexpr bool should_close_dialog() const noexcept
    {
        return progress_.state == Progress::State::Saved;
    }

    // whether `seed()` may add the run's torrent to `session`: the torrent was saved,
    // and `session` can reach the data it was made from
    [[nodiscard]] bool can_seed(Session const& session) const noexcept;

    // Adds the saved torrent to `session`, to seed it from the data it was made from.
    // Does nothing unless `can_seed(session)`: the session's type can change after a client checked.
    void seed(Session& session) const;

    // when `progress()` changes; polled every `PollInterval` while a run hashes
    sigslot::signal<> progress_changed;

private:
    // the poll that sees hashing end saves the .torrent
    void poll();

    tr_metainfo_builder builder_;
    std::future<tr_metainfo_builder::Checksums> checksums_;
    std::string torrent_file_;
    Progress progress_;
    bool cancelled_ = false;
    std::unique_ptr<tr::Timer> const timer_;
};

} // namespace tr::app
