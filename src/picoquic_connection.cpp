// SPDX-FileCopyrightText: Copyright (c) 2026 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#include "picoquic_connection.h"

#include <utility>

quicr::PicoQuicStream::PicoQuicStream(const std::uint64_t stream_id,
                                      const std::shared_ptr<Connection>& connection,
                                      std::unique_ptr<timeq::time_queue<ConnData>> tx_queue,
                                      std::shared_ptr<QuicStreamTxMetrics> tx_metrics)
  : Stream(stream_id, connection)
  , tx_data(std::move(tx_queue))
  , tx_metrics(std::move(tx_metrics))
{
}

std::shared_ptr<quicr::PicoQuicStream>
quicr::PicoQuicConnection::GetStream(const std::uint64_t stream_id) const
{
    std::lock_guard _(stream_mutex_);

    const auto it = streams_.find(stream_id);
    if (it == streams_.end()) {
        return nullptr;
    }

    return it->second;
}

std::shared_ptr<quicr::PicoQuicStream>
quicr::PicoQuicConnection::AddStream(const std::uint64_t stream_id,
                                     std::unique_ptr<timeq::time_queue<ConnData>> tx_queue,
                                     std::shared_ptr<QuicStreamTxMetrics> tx_metrics)
{
    auto stream =
      std::make_shared<PicoQuicStream>(stream_id, shared_from_this(), std::move(tx_queue), std::move(tx_metrics));

    std::lock_guard _(stream_mutex_);
    streams_[stream_id] = stream;

    return stream;
}

std::shared_ptr<quicr::PicoQuicStream>
quicr::PicoQuicConnection::GetOrAddStream(const std::uint64_t stream_id,
                                          std::unique_ptr<timeq::time_queue<ConnData>> tx_queue)
{
    std::lock_guard _(stream_mutex_);

    const auto it = streams_.find(stream_id);
    if (it != streams_.end()) {
        return it->second;
    }

    auto stream = std::make_shared<PicoQuicStream>(stream_id, shared_from_this(), std::move(tx_queue), nullptr);
    streams_.emplace(stream_id, stream);

    return stream;
}

std::shared_ptr<quicr::PicoQuicStream>
quicr::PicoQuicConnection::RemoveStream(const std::uint64_t stream_id)
{
    std::shared_ptr<PicoQuicStream> stream;

    {
        std::lock_guard _(stream_mutex_);

        const auto it = streams_.find(stream_id);
        if (it == streams_.end()) {
            return nullptr;
        }

        stream = std::move(it->second);
        streams_.erase(it);
    }

    stream->MarkClosed();

    return stream;
}

std::vector<std::shared_ptr<quicr::PicoQuicStream>>
quicr::PicoQuicConnection::GetStreams() const
{
    std::lock_guard _(stream_mutex_);

    std::vector<std::shared_ptr<PicoQuicStream>> streams;
    streams.reserve(streams_.size());

    for (const auto& [_, stream] : streams_) {
        streams.push_back(stream);
    }

    return streams;
}
