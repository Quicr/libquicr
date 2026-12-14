// SPDX-FileCopyrightText: Copyright (c) 2026 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#include "picoquic_connection.h"

#include <stdexcept>
#include <utility>

quicr::PicoQuicStream::PicoQuicStream(const std::uint64_t stream_id,
                                      const std::shared_ptr<Connection>& connection,
                                      std::unique_ptr<timeq::time_queue<ConnData>> tx_queue,
                                      std::shared_ptr<QuicStreamTxMetrics> tx_metrics,
                                      const std::optional<std::uint8_t> priority)
  : Stream(stream_id, connection)
  , tx_data(std::move(tx_queue))
  , pending_open_priority(priority)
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
                                     std::shared_ptr<QuicStreamTxMetrics> tx_metrics,
                                     const std::optional<std::uint8_t> pending_open_priority)
{
    auto stream = std::make_shared<PicoQuicStream>(
      stream_id, shared_from_this(), std::move(tx_queue), std::move(tx_metrics), pending_open_priority);

    std::lock_guard _(stream_mutex_);
    if (streams_closed_) {
        stream->MarkClosed();
        return stream;
    }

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

    auto stream =
      std::make_shared<PicoQuicStream>(stream_id, shared_from_this(), std::move(tx_queue), nullptr, std::nullopt);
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

std::vector<std::shared_ptr<quicr::PicoQuicStream>>
quicr::PicoQuicConnection::CloseStreams()
{
    std::lock_guard _(stream_mutex_);

    streams_closed_ = true;

    std::vector<std::shared_ptr<PicoQuicStream>> streams;
    streams.reserve(streams_.size());
    for (const auto& [_, stream] : streams_) {
        stream->MarkClosed();
        streams.push_back(stream);
    }

    return streams;
}

void
quicr::PicoQuicConnection::InitialiseUnidirStreamId(const std::uint64_t next_stream_id) noexcept
{
    auto expected = kUninitialisedStreamId;
    next_unidir_stream_id_.compare_exchange_strong(expected, next_stream_id, std::memory_order_relaxed);
}

std::uint64_t
quicr::PicoQuicConnection::NextStreamId(const bool bidir)
{
    if (!bidir && next_unidir_stream_id_.load(std::memory_order_relaxed) == kUninitialisedStreamId) {
        throw std::logic_error("Cannot create a WebTransport unidirectional stream before HTTP/3 setup");
    }

    auto& next_stream_id = bidir ? next_bidir_stream_id_ : next_unidir_stream_id_;
    return next_stream_id.fetch_add(4, std::memory_order_relaxed);
}
