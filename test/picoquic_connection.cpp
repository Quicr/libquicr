// SPDX-FileCopyrightText: Copyright (c) 2026 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#include <doctest/doctest.h>

#include "picoquic_connection.h"
#include "quicr/clock.h"
#include "transport_picoquic.h"

#include <timeq/tick_service.h>
#include <timeq/time_queue.h>

#include <stdexcept>

using namespace quicr;

namespace {
    /// The connection only stores the picoquic pointer, so a stand-in address is enough for these tests.
    std::shared_ptr<PicoQuicConnection> MakeConnection()
    {
        return std::make_shared<PicoQuicConnection>(
          reinterpret_cast<picoquic_cnx_t*>(0x5000), Connection::Protocol::kNativeQuic, 0, 2);
    }

    class TestTickService : public timeq::tick_service
    {
      public:
        std::chrono::microseconds get() const override { return {}; }
    };

    std::unique_ptr<timeq::time_queue<ConnData>> MakeTxQueue()
    {
        return std::make_unique<timeq::time_queue<ConnData>>(1000, 1, std::make_shared<TestTickService>());
    }
}

TEST_CASE("WebTransport client stream IDs continue across HTTP/3 setup")
{
    const auto connection = std::make_shared<PicoQuicConnection>(
      reinterpret_cast<picoquic_cnx_t*>(0x5000), Connection::Protocol::kWebTransport, 4, std::nullopt);

    CHECK_EQ(connection->NextStreamId(true), 4);
    CHECK_THROWS_AS(connection->NextStreamId(false), std::logic_error);

    connection->InitialiseUnidirStreamId(14);
    CHECK_EQ(connection->NextStreamId(true), 8);
    CHECK_EQ(connection->NextStreamId(false), 14);

    connection->InitialiseUnidirStreamId(14);
    CHECK_EQ(connection->NextStreamId(false), 18);
}

TEST_CASE("Removing a stream closes the handle its holders already have")
{
    const auto connection = MakeConnection();

    const auto stream = connection->AddStream(4, nullptr);
    const auto other = connection->AddStream(8, nullptr);

    REQUIRE(stream->IsOpen());
    REQUIRE(other->IsOpen());

    CHECK(connection->RemoveStream(4) == stream);

    // A holder outside the transport learns the stream is gone through the handle it already has.
    CHECK_FALSE(stream->IsOpen());
    CHECK(other->IsOpen());

    CHECK(connection->GetStream(4) == nullptr);

    // A second removal must report that there is nothing left to tear down.
    CHECK(connection->RemoveStream(4) == nullptr);
}

TEST_CASE("Streams are addressable by ID")
{
    const auto connection = MakeConnection();

    const auto first = connection->AddStream(4, nullptr);
    const auto second = connection->AddStream(8, nullptr);

    // A remote-initiated stream is adopted the first time data arrives on it.
    const auto received = connection->GetOrAddStream(11, nullptr);

    CHECK(connection->GetStreams().size() == 3);
    CHECK(connection->GetStream(4) == first);
    CHECK(connection->GetStream(11) == received);

    // Adopting a stream that already exists must hand back the same object, not replace it.
    CHECK(connection->GetOrAddStream(8, nullptr) == second);

    CHECK(connection->RemoveStream(8) == second);
    CHECK(connection->GetStreams().size() == 2);
}

TEST_CASE("A bidirectional stream is one object carrying both directions")
{
    const auto connection = MakeConnection();

    const auto stream = connection->AddStream(0, nullptr);

    // Receive state is adopted by the receive path, on the same object that sends.
    REQUIRE_FALSE(stream->rx_active);
    stream->rx_active = true;
    {
        const std::vector<std::uint8_t> bytes(1, 0x0f);
        std::lock_guard _(stream->rx_mutex);
        stream->rx_data.Push(bytes);
    }

    const auto same = connection->GetStream(0);
    CHECK(same->rx_active);
    {
        std::lock_guard _(same->rx_mutex);
        CHECK(same->rx_data.Size() == 1);
    }

    // Draining a closed stream gives the data back without forgetting which handler it fed.
    stream->ReleaseRxData();
    CHECK_FALSE(same->rx_active);
    {
        std::lock_guard _(same->rx_mutex);
        CHECK(same->rx_data.Empty());
    }
}

TEST_CASE("A stream is fully closed when every available direction is closed")
{
    const auto connection = MakeConnection();

    SUBCASE("Bidirectional")
    {
        auto queue = MakeTxQueue();
        const auto stream = connection->AddStream(0, std::move(queue));

        CHECK_FALSE(stream->IsFullyClosed());
        stream->rx_closed = true;
        CHECK_FALSE(stream->IsFullyClosed());
        stream->MarkTxClosed();
        CHECK(stream->IsFullyClosed());
    }

    SUBCASE("Receive-only")
    {
        const auto stream = connection->AddStream(2, nullptr);

        CHECK_FALSE(stream->IsFullyClosed());
        stream->rx_closed = true;
        CHECK(stream->IsFullyClosed());
    }

    SUBCASE("Send-only")
    {
        auto queue = MakeTxQueue();
        const auto stream = connection->AddStream(2, std::move(queue));

        CHECK_FALSE(stream->IsFullyClosed());
        stream->MarkTxClosed();
        CHECK(stream->IsFullyClosed());
    }
}

TEST_CASE("Connection owns its SETUP exchange and control streams")
{
    const auto connection = MakeConnection();
    const auto tx_control = connection->AddStream(2, MakeTxQueue());

    CHECK_FALSE(connection->IsSetupComplete());
    CHECK(connection->RecordSetupSent());
    CHECK_FALSE(connection->RecordSetupSent());
    CHECK_FALSE(connection->IsSetupComplete());

    connection->SetTxControlStream(tx_control);
    connection->SetRxControlStreamId(3);
    CHECK(connection->GetTxControlStream() == tx_control);
    CHECK(connection->GetRxControlStreamId() == 3);

    CHECK(connection->RecordSetupReceived());
    CHECK(connection->IsSetupComplete());
    CHECK_FALSE(connection->RecordSetupReceived());

    const auto received_first = MakeConnection();
    CHECK(received_first->RecordSetupReceived());
    CHECK_FALSE(received_first->IsSetupComplete());
    CHECK(received_first->RecordSetupSent());
    CHECK(received_first->IsSetupComplete());
}

TEST_CASE("Transport rejects a stream from another connection")
{
    PicoQuicTransport transport({ .host_or_ip = "127.0.0.1", .port = 4443 }, {}, false, Clock::Create(), nullptr);
    const auto first = MakeConnection();
    const auto second = MakeConnection();
    const auto stream = first->AddStream(0, MakeTxQueue());

    REQUIRE(first->GetID() == second->GetID());
    CHECK(stream->GetConnection() == first);
    CHECK_THROWS_AS(transport.Enqueue(second, stream, std::make_shared<const Bytes>(), 0, 1000, {}),
                    std::invalid_argument);
}

TEST_CASE("Stream does not extend its connection lifetime")
{
    auto connection = MakeConnection();
    const auto stream = connection->AddStream(0, MakeTxQueue());

    REQUIRE(stream->GetConnection() == connection);
    connection.reset();

    CHECK(stream->GetConnection() == nullptr);
}
