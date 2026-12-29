// SPDX-FileCopyrightText: Copyright (c) 2026 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#include "transport_picoquic.h"

#include <doctest/doctest.h>
#include <picoquic_internal.h>

#include <array>
#include <chrono>
#include <memory>
#include <mutex>
#include <vector>

using namespace quicr;

TEST_CASE("Picoquic data priority mapping at boundaries")
{
    CHECK_EQ(ToPicoquicDataPriority(0), 2);
    CHECK_EQ(ToPicoquicDataPriority(1), 2);
    CHECK_EQ(ToPicoquicDataPriority(2), 4);
    CHECK_EQ(ToPicoquicDataPriority(127), 128);
    CHECK_EQ(ToPicoquicDataPriority(128), 130);
    CHECK_EQ(ToPicoquicDataPriority(129), 130);
    CHECK_EQ(ToPicoquicDataPriority(251), 252);
    CHECK_EQ(ToPicoquicDataPriority(252), 254);
    CHECK_EQ(ToPicoquicDataPriority(253), 254);
    CHECK_EQ(ToPicoquicDataPriority(254), 254);
    CHECK_EQ(ToPicoquicDataPriority(255), 254);
}

TEST_CASE("Picoquic data priorities preserve order and reserve control priority")
{
    uint8_t previous = 0;
    for (unsigned priority = 0; priority <= 255; ++priority) {
        CAPTURE(priority);
        const auto mapped = ToPicoquicDataPriority(static_cast<uint8_t>(priority));
        CHECK_GE(mapped, 2);
        CHECK_LE(mapped, 254);
        CHECK_EQ(mapped % 2, 0);
        CHECK_GE(mapped, previous);
        previous = mapped;
    }
}

TEST_CASE("Object is kept when a packet has no room for its data")
{
    // A clock that stands still, so that the queued objects cannot expire.
    struct FixedClock : Clock
    {
        std::chrono::microseconds Get() const override { return {}; }
    };

    PicoQuicTransport transport(
      { .host_or_ip = "127.0.0.1", .port = 4443 }, {}, false, std::make_shared<FixedClock>(), nullptr);

    // The connection only stores the picoquic pointer, so a stand-in address is enough here.
    const auto connection = std::make_shared<PicoQuicConnection>(reinterpret_cast<picoquic_cnx_t*>(0x5000));
    const auto stream = connection->AddStream(4, transport.MakeStreamTxQueue());

    const auto first = std::make_shared<const std::vector<uint8_t>>(std::vector<uint8_t>{ 1, 2, 3, 4, 5 });
    const auto second = std::make_shared<const std::vector<uint8_t>>(std::vector<uint8_t>{ 6, 7, 8 });
    {
        std::lock_guard _(stream->tx_mutex);
        for (const auto& object : { first, second }) {
            stream->tx_data->push(ConnData{ connection->GetID(), 0, StreamAction::kNoAction, object, 0 }, 1000);
        }
    }

    std::vector<uint8_t> sent;

    // Ask for stream data the way picoquic does, and return whether the stream stays active.
    const auto send = [&](size_t room) {
        std::array<uint8_t, 64> packet{};
        picoquic_stream_data_buffer_argument_t context{};
        context.bytes = packet.data();
        context.byte_index = 9;
        context.byte_space = room;
        context.allowed_space = room;

        transport.SendStreamBytes(connection, stream, reinterpret_cast<uint8_t*>(&context), room);

        CHECK_LE(context.length, room);
        if (context.length > 0) {
            sent.insert(sent.end(), context.app_buffer, context.app_buffer + context.length);
        }
        return context.is_still_active != 0;
    };

    CHECK(send(0)); // Before the first byte of the first object.
    CHECK(send(2));
    CHECK(send(0)); // In the middle of the first object.
    CHECK(send(3));
    CHECK(send(0)); // Before the first byte of the last object.
    CHECK_FALSE(send(10));

    CHECK_EQ(sent, std::vector<uint8_t>{ 1, 2, 3, 4, 5, 6, 7, 8 });
}
