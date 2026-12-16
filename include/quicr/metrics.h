// SPDX-FileCopyrightText: Copyright (c) 2024 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

#include "quicr/containers/safe_queue.h"
#include "quicr/utilities/thread_safety.h"

#include <chrono>
#include <mutex>
#include <string>
#include <vector>

namespace quicr {
    /// @brief Running minimum, maximum, average, sum, and count for a sample period.
    struct MinMaxAvg
    {
        uint64_t min{ 0 }; ///< Minimum value observed in the period.
        uint64_t max{ 0 }; ///< Maximum value observed in the period.
        uint64_t avg{ 0 }; ///< Integer arithmetic mean for the period.

        uint64_t value_sum{ 0 };   ///< Sum of values observed in the period.
        uint64_t value_count{ 0 }; ///< Number of values observed in the period.

        /// @brief Compare all aggregate fields.
        /// @param other Aggregate to compare.
        /// @return Lexicographic comparison of the aggregate fields.
        constexpr auto operator<=>(const MinMaxAvg& other) const = default;

        /**
         * @brief  Add value to period
         *
         * @details Add value will update min/max/avg based on the value being added.
         *
         * @param value The value to add.
         */
        void AddValue(const uint64_t value)
        {
            min = value_count ? std::min(min, value) : value;
            max = std::max(max, value);

            value_sum += value;
            value_count++;

            if (!value_count)
                value_count = 1;

            avg = value_sum / value_count;
        }

        /// @brief Reset every aggregate field to zero.
        void Clear()
        {
            min = 0;
            max = 0;
            avg = 0;
            value_sum = 0;
            value_count = 0;
        }
    };

    /// @brief QUIC connection counters and period aggregates.
    struct QuicConnectionMetrics
    {
        uint64_t cwin_congested{ 0 };      ///< Number of times CWIN is low or zero (congested)
        uint64_t prev_cwin_congested{ 0 }; ///< Previous number of times CWIN is congested

        uint64_t tx_congested{ 0 }; ///< count of times transmit connection is considered congested

        MinMaxAvg tx_rate_bps;         ///< Rate in bits per second in period
        MinMaxAvg rx_rate_bps;         ///< Estimated rate in bits per second in period
        MinMaxAvg tx_cwin_bytes;       ///< Congestion window bytes in period
        MinMaxAvg tx_in_transit_bytes; ///< Number of bytes in transit
        MinMaxAvg rtt_us;              ///< Round trip time in microseconds in period
        MinMaxAvg srtt_us;             ///< Smooth Round trip time in microseconds in period

        uint64_t tx_retransmits{ 0 };     ///< count of retransmits
        uint64_t tx_lost_pkts{ 0 };       ///< Number of lost packets sent
        uint64_t tx_timer_losses{ 0 };    ///< Packet losses detected due to timer expiring
        uint64_t tx_spurious_losses{ 0 }; ///< Number of packet lost that were later acked

        uint64_t rx_dgrams{ 0 };       ///< count of datagrams received
        uint64_t rx_dgrams_bytes{ 0 }; ///< Number of receive datagram bytes

        uint64_t tx_dgram_cb{ 0 };       ///< count of picoquic callback for datagram can be sent
        uint64_t tx_dgram_ack{ 0 };      ///< count of picoquic callback for acked datagrams
        uint64_t tx_dgram_lost{ 0 };     ///< count of picoquic callback for lost datagrams
        uint64_t tx_dgram_spurious{ 0 }; ///< count of picoquic callback for late/delayed dgram acks

        /// @brief Compare all metric fields.
        /// @param other Metrics to compare.
        /// @return Lexicographic comparison of the metric fields.
        auto operator<=>(const QuicConnectionMetrics& other) const = default;

        /// @brief Clear the rate, congestion-window, in-transit, and RTT period aggregates.
        void ResetPeriod()
        {
            tx_rate_bps.Clear();
            rx_rate_bps.Clear();
            tx_cwin_bytes.Clear();
            tx_in_transit_bytes.Clear();
            rtt_us.Clear();
            srtt_us.Clear();
        }
    };

    /**
     * @brief Transmit metrics container for a set of QUIC streams.
     */
    struct QuicStreamTxMetrics
    {
        std::mutex mutex;

        uint64_t tx_queue_expired QUICR_GUARDED_BY(mutex){ 0 };    ///< Objects that passed their TTL while queued.
        uint64_t tx_queue_discards QUICR_GUARDED_BY(mutex){ 0 };   ///< Objects dropped because their stream ended.
        uint64_t tx_delayed_callback QUICR_GUARDED_BY(mutex){ 0 }; ///< Number of delayed transmit callbacks.

        MinMaxAvg tx_queue_size QUICR_GUARDED_BY(mutex);         ///< Transmit queue size.
        MinMaxAvg tx_callback_ms QUICR_GUARDED_BY(mutex);        ///< Time between transmit callbacks, in milliseconds.
        MinMaxAvg tx_object_duration_us QUICR_GUARDED_BY(mutex); ///< Time objects spent queued, in microseconds.
    };

    /**
     * @brief Metrics for a connection's datagram channel
     *
     * @details Datagrams share one queue per connection, so these are not attributable to a single
     *      track the way stream metrics are.
     */
    struct QuicDatagramMetrics
    {
        uint64_t enqueued_objs{ 0 };     ///< Number of objects enqueued by the application.
        uint64_t tx_queue_discards{ 0 }; ///< Objects discarded by queue clear or expiry.
        uint64_t tx_queue_expired{ 0 };  ///< Objects found expired when removed from the queue.
        MinMaxAvg tx_object_duration_us; ///< Time objects spent queued, in microseconds.

        uint64_t tx_dgrams{ 0 };       ///< Number of datagrams sent.
        uint64_t tx_dgrams_bytes{ 0 }; ///< Number of datagram bytes sent.

        /// @brief Compare all metric fields.
        /// @param other Metrics to compare.
        /// @return Lexicographic comparison of the metric fields.
        constexpr auto operator<=>(const QuicDatagramMetrics& other) const = default;

        /// @brief Clear the object queue-duration aggregate for the next period.
        void ResetPeriod() { tx_object_duration_us.Clear(); }
    };

    /// @cond

    struct UdpConnectionMetrics
    {
        uint64_t rx_no_context{ 0 }; ///< Received objects for which no receive context exists.

        uint64_t tx_no_context{ 0 };      ///< Transmit attempts for which no send context exists.
        uint64_t tx_discard_objects{ 0 }; ///< Discard-object messages sent.
    };

    /// @brief Wall-clock timestamp used by internal metrics samples.
    using MetricsTimeStamp = std::chrono::time_point<std::chrono::system_clock>;

    /// @brief Internal transport metrics sample associated with a connection.
    struct MetricsConnSample
    {
        MetricsTimeStamp sample_time; ///< Time at which the sample was taken.
        uint64_t conn_ctx_id{ 0 };    ///< Transport connection context identifier.

        /// @brief UDP metrics, when sampling a UDP transport.
        std::optional<UdpConnectionMetrics> udp_sample;

        /// @brief QUIC metrics, when sampling a QUIC transport.
        std::optional<QuicConnectionMetrics> quic_sample;

        /// @brief Construct an empty sample timestamped with the current system time.
        MetricsConnSample()
          : sample_time(std::chrono::system_clock::now())
        {
        }

        /// @brief Construct a current-time UDP sample.
        /// @param conn_id Connection context identifier.
        /// @param udp_sample UDP metrics to store.
        MetricsConnSample(const uint64_t conn_id, const UdpConnectionMetrics udp_sample)
          : sample_time(std::chrono::system_clock::now())
          , conn_ctx_id(conn_id)
          , udp_sample(udp_sample)
        {
        }

        /// @brief Construct a UDP sample with an explicit timestamp.
        /// @param sample_time Time at which the metrics were sampled.
        /// @param conn_id Connection context identifier.
        /// @param udp_sample UDP metrics to store.
        MetricsConnSample(const MetricsTimeStamp sample_time,
                          const uint64_t conn_id,
                          const UdpConnectionMetrics udp_sample)
          : sample_time(sample_time)
          , conn_ctx_id(conn_id)
          , udp_sample(udp_sample)
        {
        }

        /// @brief Construct a current-time QUIC sample.
        /// @param conn_id Connection context identifier.
        /// @param quic_sample QUIC metrics to store.
        MetricsConnSample(const uint64_t conn_id, const QuicConnectionMetrics quic_sample)
          : sample_time(std::chrono::system_clock::now())
          , conn_ctx_id(conn_id)
          , quic_sample(quic_sample)
        {
        }

        /// @brief Construct a QUIC sample with an explicit timestamp.
        /// @param sample_time Time at which the metrics were sampled.
        /// @param conn_id Connection context identifier.
        /// @param quic_sample QUIC metrics to store.
        MetricsConnSample(const MetricsTimeStamp sample_time,
                          const uint64_t conn_id,
                          const QuicConnectionMetrics quic_sample)
          : sample_time(sample_time)
          , conn_ctx_id(conn_id)
          , quic_sample(quic_sample)
        {
        }
    };

    constexpr size_t kMaxMetricsSamplesQueue = 500; ///< Maximum number of internal metric samples pending for output.

    /// @endcond

    using MetricsTimeStampUs = uint64_t; ///< Microseconds since the Unix epoch.

    /// @brief Application-facing metrics for one connection sample period.
    struct ConnectionMetrics
    {
        MetricsTimeStampUs last_sample_time; ///< Last sampled time in microseconds

        QuicConnectionMetrics quic; ///< QUIC connection metrics

        uint64_t rx_dgram_unknown_track_alias{ 0 }; ///< Received datagram with unknown track alias
        uint64_t rx_dgram_invalid_type{ 0 };        ///< Received datagram with invalid type of kObjectDatagram
        uint64_t rx_dgram_decode_failed{ 0 };       ///< Failed to decode datagram

        uint64_t rx_stream_buffer_error{ 0 };        ///< Stream buffer error that results in bad parsing
        uint64_t rx_stream_unknown_track_alias{ 0 }; ///< Received stream header with unknown track alias
        uint64_t rx_stream_invalid_type{ 0 };        ///< Invalid message type

        /// Invalid control stream message received. Should always be 0.
        uint64_t invalid_ctrl_stream_msg{ 0 };
    };

    /// @brief Application-facing receive metrics for one subscribed track.
    struct SubscribeTrackMetrics
    {
        MetricsTimeStampUs last_sample_time; ///< Last sampled time in microseconds

        uint64_t bytes_received{ 0 };   ///< sum of payload bytes received
        uint64_t objects_received{ 0 }; ///< count of objects received
    };

    /// @brief Application-facing transmit metrics for one published track.
    struct PublishTrackMetrics
    {
        MetricsTimeStampUs last_sample_time; ///< Last sampled time in microseconds

        uint64_t bytes_published{ 0 };   ///< sum of payload bytes published
        uint64_t objects_published{ 0 }; ///< count of objects published
        uint64_t opened_streams{ 0 };    ///< count of subgroup streams opened

        uint64_t objects_dropped_not_ok{ 0 }; ///< Objects dropped upon publish object call due to status not being OK

        /// @brief QUIC-specific period metrics for the published track.
        struct Quic
        {
            uint64_t tx_buffer_drops{ 0 };   ///< count of write buffer drops of data due to RESET request
            uint64_t tx_queue_discards{ 0 }; ///< Objects within their TTL dropped because their stream ended
            uint64_t tx_queue_expired{ 0 };  ///< count of objects expired before pop/front due to TTL expiry

            uint64_t tx_delayed_callback{ 0 }; ///< count of times transmit callbacks were delayed

            MinMaxAvg tx_queue_size;         ///< TX queue size in period
            MinMaxAvg tx_callback_ms;        ///< Callback time in milliseconds in period
            MinMaxAvg tx_object_duration_us; ///< TX object time in queue duration in microseconds
        } quic;                              ///< QUIC-specific metrics for the sample period.
    };

} // namespace moq
