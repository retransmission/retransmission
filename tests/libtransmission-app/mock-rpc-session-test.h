// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <chrono>
#include <cstddef> // size_t, ptrdiff_t
#include <string>
#include <tuple> // std::ignore
#include <vector>

#include <gtest/gtest.h>

#include <libtransmission/quark.h>

#include "../libtransmission/fake-timer.h"
#include "mock-rpc-server.h"
#include "session-fixtures.h"

// A Session whose client talks to a MockRpcServer, and a FakeTimerMaker for the
// object under test. The server answers every request with an empty success,
// unless a test calls `answer_nothing()`.
class MockRpcSessionTest
    : public TransmissionTest
    , public SessionUnderTest<>
{
protected:
    void TearDown() override
    {
        loop_.drain();
    }

    // Starts the client on the mock and completes its CSRF handshake, so every
    // later request reaches the mock exactly once.
    void connect()
    {
        rpc_.start(server_.url());
        std::ignore = exec_and_wait(rpc_, loop_, TR_KEY_session_stats);
        seen_ = std::size(server_.request_bodies());
    }

    // Waits for `n` more requests to reach the mock and for their replies, if any, to land,
    // then returns every request body sent since the previous call.
    [[nodiscard]] std::vector<std::string> take_bodies(size_t const n)
    {
        EXPECT_TRUE(loop_.pump_until([this, n] { return std::size(server_.request_bodies()) >= seen_ + n; }));
        loop_.drain();

        auto bodies = server_.request_bodies();
        bodies.erase(std::begin(bodies), std::begin(bodies) + static_cast<std::ptrdiff_t>(seen_));
        seen_ += std::size(bodies);
        return bodies;
    }

    // take_bodies(), each body parsed into a Request
    [[nodiscard]] std::vector<Request> take_requests(size_t const n)
    {
        auto requests = std::vector<Request>{};
        for (auto const& body : take_bodies(n)) {
            requests.push_back(parse_request(body));
        }
        return requests;
    }

    // true if no request reaches the mock for a while
    [[nodiscard]] bool no_requests()
    {
        std::ignore = loop_.quiet_for(std::chrono::milliseconds{ 50 });
        return std::size(server_.request_bodies()) == seen_;
    }

    // after the client, a base: TearDown drains the client's requests before the server goes
    MockRpcServer server_{ /*advertise_tr5=*/true };
    tr::test::FakeTimerMaker timer_maker_;
    size_t seen_ = 0;
};
