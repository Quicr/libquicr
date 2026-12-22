// SPDX-FileCopyrightText: Copyright (c) 2026 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

#include "quicr/track_name.h"

#include <cstdint>
#include <memory>
#include <vector>

namespace quicr {

    class TrackHandler;
    class Stream;

    struct Request
    {
        enum class Type
        {
            kPublish,
            kSubscribe,
            kFetch,
            kPublishNamespace,
            kSubscribeNamespace,
            kSubscribeTracks,
            kTrackStatus,
        };

        const std::uint64_t request_id;
        const Type type;
        const std::shared_ptr<Stream> stream;
        const FullTrackName name;
        std::vector<std::shared_ptr<TrackHandler>> handlers;
        const bool is_locally_initiated;

        /// The peer finished the request stream of a fetch whose objects are still to arrive on their own stream.
        bool awaiting_fetch_data{ false };

        /// The objects stream of a fetch closed. Without ordering across streams, this can precede FETCH_OK.
        bool fetch_data_ended{ false };

        std::shared_ptr<Stream> GetStream() const noexcept { return stream; }
    };

}
