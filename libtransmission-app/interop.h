// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace tr::interop
{

enum class Intent : uint8_t {
    // e.g. a remote session or a minimized window: handing it over would drop the request
    Standalone,
    Present,
    AddTorrents,
};

[[nodiscard]] constexpr Intent intent_of(bool const standalone, bool const have_torrents) noexcept
{
    if (standalone) {
        return Intent::Standalone;
    }

    return have_torrents ? Intent::AddTorrents : Intent::Present;
}

// Yes and No are the instance's own answer; the other two are calls that got none
enum class Reply : uint8_t {
    Yes,
    No,

    // the process exited, so the kernel released its config dir lock and a launch may start
    Gone,

    // No answer, and no proof the instance is gone. A busy instance looks like this.
    Unanswered,
};

// this process or another; a separately-built client sharing the config dir answers too,
// so every method must work for any implementation
class Instance
{
public:
    Instance() = default;
    Instance(Instance&&) = delete;
    Instance(Instance const&) = delete;
    Instance& operator=(Instance&&) = delete;
    Instance& operator=(Instance const&) = delete;

    virtual ~Instance() = default;

    // Gone requires the transport's proof that the process has exited; silence is Unanswered.
    // `activation_token` lets focus follow the launch; empty when the caller has none, and the
    // instance then presents without it.
    [[nodiscard]] virtual Reply present_window(std::string_view activation_token) = 0;
    [[nodiscard]] virtual Reply add_metainfo(std::string_view metainfo) = 0;

    // canonical as interop-names.h defines it; empty when the instance didn't say, e.g. a release
    // older than ConfigDir()
    // A client attached to a remote session answers with the config dir it was launched on;
    // torrents handed to it land in the session its window shows.
    [[nodiscard]] virtual std::string config_dir() = 0;

    // For log messages. Never parsed.
    [[nodiscard]] virtual std::string description() const = 0;
};

class Transport
{
public:
    Transport() = default;
    Transport(Transport&&) = delete;
    Transport(Transport const&) = delete;
    Transport& operator=(Transport&&) = delete;
    Transport& operator=(Transport const&) = delete;

    virtual ~Transport() = default;

    // `self` must outlive this Transport
    virtual void publish(Instance& self) = 0;

    // Doesn't filter by config dir: StartupCoordinator decides what matches.
    // Must never return this process.
    [[nodiscard]] virtual std::unique_ptr<Instance> find_other_instance() = 0;
};

// D-Bus, or COM on Windows; each client defines it in the transport file its build compiles
[[nodiscard]] std::unique_ptr<Transport> make_transport(std::string_view config_dir);

// a client subclasses it to add its window and its way to add a torrent
class ThisProcess : public Instance
{
public:
    explicit ThisProcess(std::string config_dir) noexcept;

    [[nodiscard]] std::string config_dir() override;
    [[nodiscard]] std::string description() const override;

private:
    std::string const config_dir_;
};

// Maps each Instance method onto its wire method in interop-names.h;
// a transport supplies only how one call travels, and description().
class RemoteInstance : public Instance
{
public:
    // With a token, tries PresentWindowWithToken first; only silence falls back to PresentWindow,
    // for a client older than the token method. A wedged client then costs one extra timeout.
    [[nodiscard]] Reply present_window(std::string_view activation_token) override;

    [[nodiscard]] Reply add_metainfo(std::string_view metainfo) override;

    // Empty when unanswered, which StartupCoordinator treats as a match:
    // a peer that has gone answers the intent call Gone.
    [[nodiscard]] std::string config_dir() override;

private:
    // a failed call or a non-bool answer is Unanswered, unless the transport can prove Gone
    [[nodiscard]] virtual Reply call_bool(std::string_view method, std::optional<std::string_view> arg) = 0;

    // nullopt when the call fails or the answer isn't a string
    [[nodiscard]] virtual std::optional<std::string> call_string(std::string_view method) = 0;
};

// the rule in interop-names.h; every ConfigDir() answer, comparison and COM moniker item uses it
[[nodiscard]] std::string canonical_config_dir(std::string_view config_dir);

// `named`, else the shared default. Created if missing: only an existing dir resolves,
// and the COM moniker lookup needs every launch to spell it the same.
[[nodiscard]] std::string launch_config_dir(std::string_view named);

// The running-object-table item a Windows client registers and a launch looks up, matched exactly,
// so this canonicalizes `config_dir` itself rather than trust the caller to have done it.
// Declared here rather than in the Windows code so that every platform can test it.
[[nodiscard]] std::string com_config_moniker_item(std::string_view config_dir);

// the single-use XDG_ACTIVATION_TOKEN or DESKTOP_STARTUP_ID, so focus may follow the launch;
// empty when the desktop gave none, e.g. from a terminal.
// GTK4 moves these before main() runs, so the GTK client calls gtr_activation_token() instead.
[[nodiscard]] std::string activation_token();

// `arg` itself, or the path of a file:// URI such as a desktop's Exec=%U hands us
[[nodiscard]] std::string local_filename(std::string_view arg);

// a URL or magnet link, rather than a base64-encoded .torrent
[[nodiscard]] bool is_metainfo_link(std::string_view arg);

// Reports each unusable argument on stderr: a handed-over launch never reaches the
// client code, and StartupCoordinator's nothing-to-add exit relies on the report.
[[nodiscard]] std::vector<std::string> encode_metainfo_args(std::vector<std::string> const& args);

// files and file:// URIs become base64 .torrent contents; URLs and magnet links pass through;
// nullopt if a file can't be read
[[nodiscard]] std::optional<std::string> encode_metainfo_arg(std::string_view arg);

// The one place that decides what counts as a torrent, rather than once per client.
// nullopt for a link, bad base64, or a non-torrent; ask is_metainfo_link() first,
// since a link is the other form, not a malformed torrent
[[nodiscard]] std::optional<std::string> decode_metainfo_torrent(std::string_view metainfo);

} // namespace tr::interop
