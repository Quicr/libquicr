// SPDX-FileCopyrightText: Copyright (c) 2026 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

#include "containers/priority_queue.h"
#include "quicr/connection.h"
#include "quicr/containers/safe_queue.h"
#include "quicr/metrics.h"
#include "quicr/transport.h"
#include "stream.h"

#include <pico_webtransport.h>
#include <picoquic.h>
#include <picoquic_config.h>
#include <timeq/time_queue.h>

#include <atomic>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace quicr {

    /**
     * @brief State for a single QUIC stream, sending and receiving
     *
     * @details Streams are created and torn down on the picoquic thread, but handles are held by
     *      application threads and by picoquic itself, which stores one as the opaque app stream
     *      context. Holding a handle keeps the state alive for the duration of a call even if
     *      another thread erases the stream concurrently.
     *
     *      A stream carries both directions, so a bidirectional stream is one object rather than a
     *      send entry and an unrelated receive buffer. Receive-only streams, which the remote peer
     *      opened, have no transmit queue; send-only streams never receive.
     */
    class PicoQuicStream : public Stream
    {
      public:
        PicoQuicStream(std::uint64_t stream_id,
                       const std::shared_ptr<Connection>& connection,
                       std::unique_ptr<timeq::time_queue<ConnData>> tx_queue,
                       std::shared_ptr<QuicStreamTxMetrics> tx_metrics,
                       std::optional<std::uint8_t> priority = std::nullopt);

        ~PicoQuicStream() = default;

        /// @returns Owning handle to this stream, for internals that hold only a raw pointer.
        std::shared_ptr<PicoQuicStream> SharedFromThis()
        {
            return std::static_pointer_cast<PicoQuicStream>(shared_from_this());
        }

        /// @returns True once every direction available on this stream has closed.
        bool IsFullyClosed() const noexcept
        {
            const bool is_bidir = (GetStreamId() & 0x2) == 0;
            if (is_bidir) {
                return tx_closed.load(std::memory_order_acquire) && rx_closed;
            }
            return tx_data != nullptr ? tx_closed.load(std::memory_order_acquire) : rx_closed;
        }

        /**
         * Reset the TX object buffer
         */
        void ResetTxObject() QUICR_REQUIRES(tx_mutex)
        {
            tx_object = nullptr;
            tx_object_offset = 0;
        }

        /**
         * Close the send direction.
         */
        void MarkTxClosed()
        {
            if (tx_data == nullptr) {
                return;
            }
            std::lock_guard _(tx_mutex);
            tx_closed.store(true, std::memory_order_release);
        }

      public:
        /// Instructs that the stream should be closed upon empty
        bool close_on_empty : 1 { false };

        /// Instructs to use reset when closing stream
        bool close_using_reset : 1 { false };

        /// The priority of the stream.
        uint8_t priority{ 0 };

        /// Pending objects to be written to the network
        const std::unique_ptr<timeq::time_queue<ConnData>> tx_data QUICR_PT_GUARDED_BY(tx_mutex);

        /// Guards tx state; Enqueue runs on application threads, send on the picoquic thread
        std::mutex tx_mutex;

        /// True once the send direction has been closed or reset.
        std::atomic<bool> tx_closed{ false };

        /// Current object that is being sent as a byte stream
        std::shared_ptr<const std::vector<uint8_t>> tx_object QUICR_GUARDED_BY(tx_mutex);

        /// Pointer offset to next byte to send
        size_t tx_object_offset{ 0 };

        // The last ticks when TX callback was run
        uint64_t last_tx_tick{ 0 };

        // Priority used to open the stream.
        std::optional<std::uint8_t> pending_open_priority;

        /// WebTransport stream context (only used in WebTransport mode)
        h3zero_stream_ctx_t* wt_stream_ctx{ nullptr };

        /// TX metrics container, if any.
        const std::shared_ptr<QuicStreamTxMetrics> tx_metrics;

        /// Delayed transmit callbacks since the last congestion check, which runs on its own cadence
        std::uint64_t tx_delayed_since_cc_check{ 0 };

        /**
         * @name Receive state
         *
         * @details Touched only on the picoquic thread. The received data itself, and the handler
         *      that consumes it, live on `Stream` since they are what the delegate is handed.
         */
        ///@{

        /// Indicates if the receive side is closed
        bool rx_closed{ false };

        /// True once the closed stream has been checked for removal, so its queue gets one drain pass
        bool rx_checked_once{ false };

        ///@}
    };

    class PicoQuicConnection : public Connection
    {
      public:
        PicoQuicConnection(picoquic_cnx_t* cnx,
                           Protocol api,
                           std::uint64_t next_bidir_stream_id,
                           std::optional<std::uint64_t> next_unidir_stream_id)
          : Connection(reinterpret_cast<std::uint64_t>(cnx), api)
          , pq_cnx(cnx)
          , dgram_rx_data(std::make_shared<SafeQueue<std::shared_ptr<const Bytes>>>())
          , next_bidir_stream_id_(next_bidir_stream_id)
          , next_unidir_stream_id_(next_unidir_stream_id.value_or(kUninitialisedStreamId))
        {
        }

        virtual ~PicoQuicConnection() = default;

        /**
         * @name Stream access
         *
         * @details The connection is the sole owner of every stream on it, sending and receiving
         *      alike, so a bidirectional stream is one object rather than an entry in two unrelated
         *      registries. Streams are added and removed on the picoquic thread while application
         *      threads queue data on them, so the container is guarded by its own mutex. Callers
         *      receive an owning handle rather than a pointer into the container, which keeps the
         *      stream alive for the duration of the call even if another thread removes it
         *      concurrently.
         *
         * @warning `stream_mutex_` MUST NOT be held while calling picoquic or any transport method, to
         *      keep it a leaf lock. It may be taken while holding the transport's state mutex, never
         *      the other way around.
         */
        ///@{

        /// @returns Handle to the stream, or nullptr if no such stream exists.
        std::shared_ptr<PicoQuicStream> GetStream(std::uint64_t stream_id) const;

        /**
         * @returns Handle to the newly created stream, replacing any existing stream with that ID.
         *
         * @param stream_id   QUIC stream ID
         * @param tx_queue    Transmit queue, or nullptr for a receive-only stream
         * @param tx_metrics  Transmit metrics the stream records into, if any.
         * @param priority    Priority to open the stream in picoquic with.
         */
        std::shared_ptr<PicoQuicStream> AddStream(std::uint64_t stream_id,
                                                  std::unique_ptr<timeq::time_queue<ConnData>> tx_queue,
                                                  std::shared_ptr<QuicStreamTxMetrics> tx_metrics = nullptr,
                                                  std::optional<std::uint8_t> priority = std::nullopt);

        /**
         * @returns Handle to the existing stream, creating one if absent.
         *
         * @details For remote-initiated streams, which the transport first learns about when data
         *      arrives on them. A bidirectional stream is a request the application replies on, so it
         *      is given a TX queue; a unidirectional one is receive-only and passes nullptr.
         */
        std::shared_ptr<PicoQuicStream> GetOrAddStream(std::uint64_t stream_id,
                                                       std::unique_ptr<timeq::time_queue<ConnData>> tx_queue);

        /// @returns Handle to the removed stream, or nullptr if no such stream existed.
        std::shared_ptr<PicoQuicStream> RemoveStream(std::uint64_t stream_id);

        /// @returns Snapshot of all streams, safe to iterate without holding the lock.
        std::vector<std::shared_ptr<PicoQuicStream>> GetStreams() const;

        /**
         * @brief Close and return all streams.
         * @returns All opened and now closed streams.
         */
        std::vector<std::shared_ptr<PicoQuicStream>> CloseStreams();

        /**
         * @brief Seed the WebTransport client's unidirectional stream IDs after HTTP/3 setup.
         * @details picoquic thread only.
         */
        void InitialiseUnidirStreamId(std::uint64_t next_stream_id) noexcept;

        /**
         * @brief Move to the next available stream ID.
         * @param bidir True for bidirectional streams, false for unidir.
         * @return New stream ID to use.
         * @throws std::logic_error if HTTP/3 still owns the unidirectional stream ID space.
         */
        std::uint64_t NextStreamId(bool bidir);

        ///@}

      public:
        /// Picoquic connection/path context
        picoquic_cnx_t* pq_cnx = nullptr;

        /// Picoquic shard ID.
        std::size_t shard_idx{ 0 };

        /// Datagram pending objects to be written to the network
        std::shared_ptr<PriorityQueue<ConnData>> dgram_tx_data;

        /// Buffered datagrams received from the network
        const std::shared_ptr<SafeQueue<std::shared_ptr<const Bytes>>> dgram_rx_data;

        /// True while a receive notification for the datagram queue is pending
        std::atomic<bool> dgram_notify_pending{ false };

        /// Priority last given to picoquic for this connection's datagrams; unset until the first send
        std::optional<std::uint8_t> dgram_priority;

        /// Metrics for the connection's single datagram channel
        QuicDatagramMetrics dgram_metrics;

        /**
         * WebTransport stream ID to stream mapping
         *
         * @details WebTransport cannot use picoquic's app stream context slot, because picowt owns it
         * and stores its own `h3zero_stream_ctx_t*` there. This is the fallback lookup for that path.
         * The mapping does not own the streams; the connection does.
         */
        std::map<std::uint64_t, std::weak_ptr<PicoQuicStream>> wt_stream_to_stream;

        /// WebTransport HTTP/3 context for this connection (only used in WebTransport mode)
        /// - Server mode: created by h3zero_callback per connection
        /// - Client mode: created by picowt_prepare_client_cnx per connection
        h3zero_callback_ctx_t* wt_h3_ctx{ nullptr };

        /// WebTransport control stream context for this connection (only used in WebTransport mode)
        h3zero_stream_ctx_t* wt_control_stream_ctx{ nullptr };

        /// True if this connection owns the wt_h3_ctx and should free it on cleanup (client mode)
        /// False for server mode where h3zero manages the h3_ctx lifecycle
        bool wt_h3_ctx_owned{ false };

        /// Client mode: connection-specific authority (server:port)
        std::string wt_authority;

        /// WebTransport capsule accumulator for control stream message parsing
        /// Used to parse CLOSE_WEBTRANSPORT_SESSION and other capsules
        picowt_capsule_t wt_capsule{};

        char peer_addr_text[45]{ 0 };

        std::uint16_t peer_port{ 0 };

        sockaddr_storage peer_addr;

        // States
        bool is_congested{ false };

        /// Interval gauge count of consecutive not congested checks
        std::uint16_t not_congested_gauge{ 0 };

        // Metrics
        QuicConnectionMetrics metrics;

      private:
        static constexpr auto kUninitialisedStreamId = std::numeric_limits<std::uint64_t>::max();

        /// Every stream on this connection, sending and receiving, keyed by stream ID
        std::map<std::uint64_t, std::shared_ptr<PicoQuicStream>> streams_;

        /// Guards streams_
        mutable std::mutex stream_mutex_;

        /// True once the connection has closed its streams
        bool streams_closed_ QUICR_GUARDED_BY(stream_mutex_){ false };

        /// ID for the next bidirectional stream
        std::atomic<std::uint64_t> next_bidir_stream_id_;

        /// ID for the next unidirectional stream
        std::atomic<std::uint64_t> next_unidir_stream_id_;
    };
}
