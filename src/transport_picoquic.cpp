// SPDX-FileCopyrightText: Copyright (c) 2024 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#include "transport_picoquic.h"

#include "containers/priority_queue.h"
#include "picoquic_connection.h"
#include "quicr/clock.h"
#include "quicr/containers/safe_queue.h"
#include "quicr/containers/stream_buffer.h"
#include "quicr/log.h"
#include "quicr/metrics.h"
#include "quicr/session.h"
#include "quicr/utilities/defer.h"

#include <autoqlog.h>
#include <democlient.h>
#include <h3zero_uri.h>
#include <pico_webtransport.h>
#include <picoqmux.h>
#include <picoquic.h>
#include <picoquic_bbr.h>
#include <picoquic_c4.h>
#include <picoquic_config.h>
#include <picoquic_cubic.h>
#include <picoquic_internal.h>
#include <picoquic_newreno.h>
#include <picoquic_packet_loop.h>
#include <picoquic_utils.h>
#include <picosocks.h>
#include <timeq/tick_service.h>
#include <timeq/time_queue.h>
#include <tls_api.h>

#include <array>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <future>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <sys/socket.h>
#endif

#if defined(__linux__)
#include <net/ethernet.h>
#include <netpacket/packet.h>
#endif

using namespace quicr;

constexpr const char* kMoqtAlpn = "moqt-18";
constexpr const char* kMoqtQmuxAlpn = "moqt-18qx";

class TickServiceAdaptor : public timeq::tick_service
{
  public:
    TickServiceAdaptor(std::shared_ptr<Clock> clock)
      : clock_(std::move(clock))
    {
    }

    std::chrono::microseconds get() const override { return clock_->Get(); }

  private:
    std::shared_ptr<Clock> clock_;
};

/* ============================================================================
 * PicoQuic Callbacks
 * ============================================================================
 */

[[maybe_unused]]
static std::string
ToHex(std::span<const uint8_t>& data)
{
    std::stringstream hex(std::ios_base::out);
    hex.flags(std::ios::hex);
    for (const auto& byte : data) {
        hex << std::setw(2) << std::setfill('0') << int(byte);
    }
    return hex.str();
}

// Callback for PicoQuic events over Raw QUIC MoQ alpn
static int
PqEventCb(picoquic_cnx_t* pq_cnx,
          uint64_t stream_id,
          uint8_t* bytes,
          size_t length,
          picoquic_call_back_event_t fin_or_event,
          void* callback_ctx,
          void* v_stream_ctx)
try {
    PicoQuicTransport* transport = static_cast<PicoQuicTransport*>(callback_ctx);
    const auto conn_id = reinterpret_cast<uint64_t>(pq_cnx);

    bool is_fin = false;

    if (transport == NULL) {
        return PICOQUIC_ERROR_UNEXPECTED_ERROR;
    }

    /*
     * Picoquic stores the app stream context as an opaque void*, so it can only hand back a raw pointer.
     * Promote it to an owning handle once here; that keeps the stream alive for the duration of this
     * callback even if it is torn down while we are running. The transport clears picoquic's pointer
     * before dropping its last reference, so a non-null pointer here always names a live stream.
     */
    auto* const raw_stream = static_cast<PicoQuicStream*>(v_stream_ctx);
    std::shared_ptr<PicoQuicStream> stream = raw_stream ? raw_stream->SharedFromThis() : nullptr;

    switch (fin_or_event) {

        case picoquic_callback_prepare_datagram: {
            // length is the max allowed data length
            if (auto connection = transport->GetConnection(conn_id)) {
                connection->metrics.tx_dgram_cb++;

                transport->SendNextDatagram(connection, bytes, length);

                if (picoquic_get_cwin(pq_cnx) < kPqCcLowCwin) { // Congested if less than 8K or near jumbo MTU size
                    connection->metrics.cwin_congested++;
                }
            }

            break;
        }

        case picoquic_callback_datagram_acked:
            //   bytes carries the original packet data
            if (auto connection = transport->GetConnection(conn_id)) {
                connection->metrics.tx_dgram_ack++;
            }
            break;

        case picoquic_callback_datagram_spurious:
            if (auto connection = transport->GetConnection(conn_id)) {
                connection->metrics.tx_dgram_spurious++;
            }
            break;

        case picoquic_callback_datagram_lost:
            if (auto connection = transport->GetConnection(conn_id)) {
                connection->metrics.tx_dgram_lost++;
            }
            break;

        case picoquic_callback_datagram: {
            if (auto connection = transport->GetConnection(conn_id)) {
                transport->OnRecvDatagram(connection, bytes, length);
            }
            break;
        }

        case picoquic_callback_prepare_to_send: {
            const auto connection = transport->GetConnection(conn_id);

            if (picoquic_get_cwin(pq_cnx) < kPqCcLowCwin) {
                // Congested if less than 8K or near jumbo MTU size
                if (connection) {
                    connection->metrics.cwin_congested++;
                }
            }

            if (stream == nullptr) {
                // picoquic calls this again even after reset/fin, here we ignore it
                QUICR_LOGGER_INFO(transport->logger, "conn_id: {} stream_id: {} context is null", conn_id, stream_id);
                break;
            }

            transport->SendStreamBytes(connection, stream, bytes, length);
            break;
        }

        case picoquic_callback_stream_fin:
            is_fin = true;
            [[fallthrough]];
        case picoquic_callback_stream_data: {
            auto connection = transport->GetConnection(conn_id);
            if (connection == nullptr) {
                break;
            }

            transport->OnRecvStreamBytes(connection, stream, stream_id, is_fin, std::span{ bytes, length });

            if (is_fin) {
                QUICR_LOGGER_DEBUG(transport->logger, "Received FIN for stream {}", stream_id);

                picoquic_reset_stream_ctx(pq_cnx, stream_id);

                // OnRecvStreamBytes adopts a remote-initiated stream, so re-read the handle here.
                if (const auto rx_stream = stream ? stream : connection->GetStream(stream_id)) {
                    rx_stream->rx_closed = true;
                    transport->OnStreamClosed(rx_stream, StreamClosedFlag::kFin);
                    if (rx_stream->IsFullyClosed()) {
                        transport->EraseStreamState(connection, stream_id);
                    }
                }
            }

            break;
        }

        case picoquic_callback_stop_sending: {
            // Stop sending is basically a reset initiated by the other side. MOQT suggests to RESET on this
            QUICR_LOGGER_DEBUG(
              transport->logger, "Received STOP_SENDING stream conn_id: {} stream_id: {}", conn_id, stream_id);
            picoquic_reset_stream(pq_cnx, stream_id, 0);

            if (auto connection = transport->GetConnection(conn_id)) {
                if (const auto tx_stream = stream ? stream : connection->GetStream(stream_id)) {
                    tx_stream->MarkTxClosed();
                    transport->OnStreamClosed(tx_stream, StreamClosedFlag::kStopSending);
                    if (tx_stream->IsFullyClosed()) {
                        transport->EraseStreamState(connection, stream_id);
                    }
                }
            }
            break;
        }

        case picoquic_callback_stream_reset: {
            QUICR_LOGGER_DEBUG(
              transport->logger, "Received RESET stream conn_id: {} stream_id: {}", conn_id, stream_id);

            if (auto connection = transport->GetConnection(conn_id)) {
                if (const auto rx_stream = stream ? stream : connection->GetStream(stream_id)) {
                    rx_stream->rx_closed = true;
                    transport->OnStreamClosed(rx_stream, StreamClosedFlag::kReset);
                    if (rx_stream->IsFullyClosed()) {
                        picoquic_reset_stream_ctx(pq_cnx, stream_id);
                        transport->EraseStreamState(connection, stream_id);
                    }
                }
            }

            break;
        }

        case picoquic_callback_stream_released: {
            /*
             * Picoquic has retired the stream and promises never to hand this pointer back. It only
             * fires when the context is still set, so reaching here means picoquic finished with the
             * stream before the transport tore it down. Drop our state now; there is nothing left to
             * unlink, and the stream is already gone from picoquic's table.
             */
            QUICR_LOGGER_DEBUG(
              transport->logger, "Stream released by picoquic conn_id: {} stream_id: {}", conn_id, stream_id);
            if (auto connection = transport->GetConnection(conn_id)) {
                connection->RemoveStream(stream_id);
            }

            break;
        }

        case picoquic_callback_almost_ready:
            break;

        case picoquic_callback_path_suspended:
            break;

        case picoquic_callback_path_deleted:
            break;

        case picoquic_callback_path_available:
            break;

        case picoquic_callback_path_quality_changed:
            break;

        case picoquic_callback_pacing_changed: {
            const auto cwin_bytes = picoquic_get_cwin(pq_cnx);
            const auto rtt_us = picoquic_get_rtt(pq_cnx);
            picoquic_path_quality_t path_quality;
            picoquic_get_path_quality(pq_cnx, pq_cnx->path[0]->unique_path_id, &path_quality);

            QUICR_LOGGER_INFO(
              transport->logger,
              "Pacing rate changed; conn_id: {} rate Kbps: {} cwin_bytes: {} rtt_us: {} rate Kbps: {} cwin_bytes: "
              "{} rtt_us: {} rtt_max: {} rtt_sample: {} lost_pkts: {} bytes_in_transit: {} recv_rate_Kbps: {}",
              conn_id,
              stream_id * 8 / 1000,
              cwin_bytes,
              rtt_us,
              path_quality.pacing_rate * 8 / 1000,
              path_quality.cwin,
              path_quality.rtt,
              path_quality.rtt_max,
              path_quality.rtt_sample,
              path_quality.lost,
              path_quality.bytes_in_transit,
              path_quality.receive_rate_estimate * 8 / 1000);
            break;
        }

        case picoquic_callback_application_close:
            QUICR_LOGGER_INFO(transport->logger, "Application closed conn_id: {}", conn_id);
            [[fallthrough]];
        case picoquic_callback_close: {
            uint64_t app_reason_code = picoquic_get_application_error(pq_cnx);
            std::ostringstream log_msg;
            log_msg << "Closing connection conn_id: " << conn_id << " stream_id: " << stream_id;

            switch (picoquic_get_local_error(pq_cnx)) {
                case PICOQUIC_ERROR_IDLE_TIMEOUT:
                    log_msg << " Idle timeout";
                    app_reason_code = static_cast<uint64_t>(AppReasonForClose::kIdleTimeout);
                    break;

                default:
                    app_reason_code = picoquic_get_remote_error(pq_cnx);
                    log_msg << " local_error: " << picoquic_get_local_error(pq_cnx)
                            << " remote_error: " << picoquic_get_remote_error(pq_cnx)
                            << " app_error: " << picoquic_get_application_error(pq_cnx);
            }

            picoquic_set_callback(pq_cnx, NULL, NULL);

            auto connection = transport->GetConnection(conn_id);
            if (connection) {
                log_msg << " remote: " << connection->peer_addr_text;
            }

            QUICR_LOGGER_INFO(transport->logger, log_msg.str());

            switch (app_reason_code) {
                case static_cast<uint64_t>(AppReasonForClose::kIdleTimeout):
                case static_cast<uint64_t>(AppReasonForClose::kShutdown):
                case static_cast<uint64_t>(AppReasonForClose::kRemoteRequestClose):
                case static_cast<uint64_t>(AppReasonForClose::kNotAuthorized):
                case static_cast<uint64_t>(AppReasonForClose::kProtocolViolation):
                case static_cast<uint64_t>(AppReasonForClose::kInternalError):
                    transport->CloseInternal(connection, static_cast<AppReasonForClose>(app_reason_code));
                    break;
                default:
                    transport->CloseInternal(connection, AppReasonForClose::kUnknown);
                    break;
            }

            if (!transport->is_server_mode && transport->Status() == TransportStatus::kShutdown) {
                // TODO: Fix picoquic. Apparently picoquic is not processing return values for this callback
                return PICOQUIC_NO_ERROR_TERMINATE_PACKET_LOOP;
            }

            return 0;
        }

        case picoquic_callback_ready: { // Connection callback, not per stream
            if (transport->is_server_mode) {
                QUICR_LOGGER_INFO(transport->logger,
                                  "PqEventCb: Creating connection context in picoquic_callback_ready");
                auto connection = transport->CreateConnection(pq_cnx);
                transport->HandleNewConnection(connection);
                transport->OnConnectionStatus(connection, TransportStatus::kReady);
            } else {
                // Client - for raw QUIC connections only, WebTransport connections use DefaultWebTransportCallback
                auto connection = transport->GetConnection(conn_id);
                if (connection && connection->GetProtocol() != Connection::Protocol::kWebTransport) {
                    transport->SetStatus(TransportStatus::kReady);
                    transport->OnConnectionStatus(connection, TransportStatus::kReady);
                }
                // WebTransport clients will get status updates via DefaultWebTransportCallback
            }

            (void)picoquic_mark_datagram_ready(pq_cnx, 1);

            break;
        }

        default:
            QUICR_LOGGER_DEBUG(transport->logger, "Got event {}", static_cast<int>(fin_or_event));
            break;
    }

    return 0;
} catch (const std::exception& e) {
    if (auto* transport = static_cast<PicoQuicTransport*>(callback_ctx)) {
        QUICR_LOGGER_ERROR(
          transport->logger, "Unhandled exception in PqEventCb, failing connection: {}", std::string_view(e.what()));
    }
    return PICOQUIC_ERROR_UNEXPECTED_ERROR;
} catch (...) {
    if (auto* transport = static_cast<PicoQuicTransport*>(callback_ctx)) {
        QUICR_LOGGER_ERROR(transport->logger, "Unhandled exception in PqEventCb, failing connection");
    }
    return PICOQUIC_ERROR_UNEXPECTED_ERROR;
}

// Callback for picoquic packet loop
static int
PqLoopCb(picoquic_quic_t* quic, picoquic_packet_loop_cb_enum cb_mode, void* callback_ctx, void* callback_arg)
try {
    auto* shard = static_cast<PicoQuicTransport::Shard*>(callback_ctx);
    int ret = 0;

    if (shard == NULL || shard->transport == NULL) {
        std::cerr << "picoquic transport was called with NULL transport" << '\n';
        return PICOQUIC_ERROR_UNEXPECTED_ERROR;
    }

    PicoQuicTransport* transport = shard->transport;

    shard->thread_id.store(std::this_thread::get_id(), std::memory_order_release);

    if (transport->Status() == TransportStatus::kDisconnected) {
        return PICOQUIC_NO_ERROR_TERMINATE_PACKET_LOOP;
    }

    const bool marked_active = transport->ProcessMarkActive(*shard);
    transport->PqRunner(*shard);

    switch (cb_mode) {
        case picoquic_packet_loop_ready: {
            const char* tx_method = picoquic_tx_method_to_string(picoquic_tx_method_sendmsg);
            const char* tx_reason = "";
            if (shard->quic_network_thread_ctx != nullptr) {
                tx_method = picoquic_tx_method_to_string(shard->quic_network_thread_ctx->tx_method);
                tx_reason = shard->quic_network_thread_ctx->tx_method_reason;
            }
            if (tx_reason != nullptr && tx_reason[0] != '\0') {
                QUICR_LOGGER_INFO(transport->logger,
                                  "packet_loop_ready, TX method: {} ({})",
                                  std::string_view(tx_method),
                                  std::string_view(tx_reason));
            } else {
                QUICR_LOGGER_INFO(transport->logger, "packet_loop_ready, TX method: {}", std::string_view(tx_method));
            }

            if (transport->is_server_mode)
                transport->SetStatus(TransportStatus::kReady);

            if (callback_arg != nullptr) {
                auto* options = static_cast<picoquic_packet_loop_options_t*>(callback_arg);
                options->do_time_check = 1;
            }

            break;
        }

        case picoquic_packet_loop_after_receive:
            //        log_msg << "packet_loop_after_receive";
            //        transport->logger.log(LogLevel::debug, log_msg.str());
            break;

        case picoquic_packet_loop_after_send:
            //        log_msg << "packet_loop_after_send";
            //        transport->logger.log(LogLevel::debug, log_msg.str());
            break;

        case picoquic_packet_loop_port_update:
            QUICR_LOGGER_DEBUG(transport->logger, "packet_loop_port_update");
            break;

        case picoquic_packet_loop_time_check: {
            packet_loop_time_check_arg_t* targ = static_cast<packet_loop_time_check_arg_t*>(callback_arg);

            // Marks update picoquic wake time, but delta_t was computed before this callback.
            // Zero it so the loop skips poll and sends instead of waiting.
            if (marked_active) {
                targ->delta_t = 0;
            } else if (targ->delta_t > kCongestionCheckInterval) {
                targ->delta_t = kCongestionCheckInterval;
            }

            if (!shard->pq_loop_prev_time) {
                shard->pq_loop_prev_time = targ->current_time;
            }

            if (targ->current_time - shard->pq_loop_metrics_prev_time >= transport->MetricsSampleIntervalUs()) {
                // Use this time to clean up streams that have been closed
                transport->RemoveClosedStreams(shard->index);

                if (shard->pq_loop_metrics_prev_time) {
                    transport->EmitMetrics(shard->index);
                }

                shard->pq_loop_metrics_prev_time = targ->current_time;
            }

            if (targ->current_time - shard->pq_loop_prev_time > kCongestionCheckInterval) {

                transport->CheckConnsForCongestion(shard->index);

                shard->pq_loop_prev_time = targ->current_time;
            }

            break;
        }

        case picoquic_packet_loop_wake_up:
            // Stop loop if done shutting down
            if (transport->Status() == TransportStatus::kShutdown) {
                return PICOQUIC_NO_ERROR_TERMINATE_PACKET_LOOP;
            }

            if (transport->Status() == TransportStatus::kShuttingDown) {
                QUICR_LOGGER_INFO(transport->logger, "picoquic is shutting down shard {0}", shard->index);

                picoquic_cnx_t* close_cnx = picoquic_get_first_cnx(quic);

                while (close_cnx != NULL) {
                    QUICR_LOGGER_INFO(
                      transport->logger, "Closing connection id {}", reinterpret_cast<uint64_t>(close_cnx));
                    transport->CloseInternal(transport->GetConnection(reinterpret_cast<uint64_t>(close_cnx)),
                                             AppReasonForClose::kShutdown);
                    close_cnx = picoquic_get_next_cnx(close_cnx);
                }

                transport->SetStatus(TransportStatus::kShutdown);

                return PICOQUIC_NO_ERROR_TERMINATE_PACKET_LOOP;
            }

            break;

        default:
            // ret = PICOQUIC_ERROR_UNEXPECTED_ERROR;
            QUICR_LOGGER_WARN(transport->logger, "pq_loop_cb() does not implement ", std::to_string(cb_mode));
            break;
    }

    return ret;
} catch (const std::exception& e) {
    if (auto* shard = static_cast<PicoQuicTransport::Shard*>(callback_ctx); shard && shard->transport) {
        QUICR_LOGGER_ERROR(shard->transport->logger,
                           "Unhandled exception in PqLoopCb, stopping packet loop: {}",
                           std::string_view(e.what()));
    }
    return PICOQUIC_ERROR_UNEXPECTED_ERROR;
} catch (...) {
    if (auto* shard = static_cast<PicoQuicTransport::Shard*>(callback_ctx); shard && shard->transport) {
        QUICR_LOGGER_ERROR(shard->transport->logger, "Unhandled exception in PqLoopCb, stopping packet loop");
    }
    return PICOQUIC_ERROR_UNEXPECTED_ERROR;
}

// Helper function to convert WebTransport event enum to string
static std::string_view
WtEventToString(picohttp_call_back_event_t wt_event)
{
    switch (wt_event) {
        case picohttp_callback_get:
            return "picohttp_callback_get";
        case picohttp_callback_post:
            return "picohttp_callback_post";
        case picohttp_callback_connecting:
            return "picohttp_callback_connecting";
        case picohttp_callback_connect:
            return "picohttp_callback_connect";
        case picohttp_callback_connect_refused:
            return "picohttp_callback_connect_refused";
        case picohttp_callback_connect_accepted:
            return "picohttp_callback_connect_accepted";
        case picohttp_callback_post_data:
            return "picohttp_callback_post_data";
        case picohttp_callback_post_fin:
            return "picohttp_callback_post_fin";
        case picohttp_callback_provide_data:
            return "picohttp_callback_provide_data";
        case picohttp_callback_post_datagram:
            return "picohttp_callback_post_datagram";
        case picohttp_callback_provide_datagram:
            return "picohttp_callback_provide_datagram";
        case picohttp_callback_reset:
            return "picohttp_callback_reset";
        case picohttp_callback_stop_sending:
            return "picohttp_callback_stop_sending";
        case picohttp_callback_deregister:
            return "picohttp_callback_deregister";
        case picohttp_callback_free:
            return "picohttp_callback_free";
        default:
            return "unknown";
    }
}

// Helper to get connection context with logging on failure
static std::shared_ptr<PicoQuicConnection>
GetConnCtxForWT(PicoQuicTransport* transport, std::uint64_t conn_id, picohttp_call_back_event_t wt_event)
{
    auto connection = transport->GetConnection(conn_id);
    if (!connection) {
        QUICR_LOGGER_WARN(
          transport->logger, "DefaultWT: {} No connection context for conn_id {}", WtEventToString(wt_event), conn_id);
    }
    return connection;
}

// Helper to get the stream from the WebTransport stream mapping
static std::shared_ptr<PicoQuicStream>
GetStreamForWT(const std::shared_ptr<PicoQuicConnection>& connection, uint64_t stream_id)
{
    if (!connection) {
        return nullptr;
    }

    const auto it = connection->wt_stream_to_stream.find(stream_id);
    if (it == connection->wt_stream_to_stream.end()) {
        return nullptr;
    }

    return it->second.lock();
}

// Helper to drop a stream and remove it from the WebTransport stream mapping
static void
ClearStreamForWT(const std::shared_ptr<PicoQuicConnection>& connection, uint64_t stream_id)
{
    if (!connection) {
        return;
    }

    if (connection->wt_stream_to_stream.erase(stream_id) > 0) {
        connection->RemoveStream(stream_id);
    }
}

// Callback for PicoQuic events over MoQ over Webtransport /relay path
static int
DefaultWebTransportCallback(picoquic_cnx_t* cnx,
                            uint8_t* bytes,
                            size_t length,
                            picohttp_call_back_event_t wt_event,
                            h3zero_stream_ctx_t* stream_ctx,
                            void* path_app_ctx)
try {
    auto* transport = static_cast<PicoQuicTransport*>(path_app_ctx);
    if (!transport) {
        return -1;
    }

    auto conn_id = reinterpret_cast<std::uint64_t>(cnx);
    int ret = 0;

    switch (wt_event) {
        case picohttp_callback_connecting:
            // Called when initiating WebTransport connect
            QUICR_LOGGER_TRACE(
              transport->logger, "DefaultWT: {} for connection {}", WtEventToString(wt_event), conn_id);
            break;

        case picohttp_callback_connect:
            /* A connect has been received on this stream, and could be accepted.
             */
            QUICR_LOGGER_TRACE(transport->logger,
                               "DefaultWT: {} connect received on path for connection {}",
                               WtEventToString(wt_event),
                               conn_id);

            if (transport->is_server_mode) {
                // Accept the incoming WebTransport connection
                // This initializes wt_context_, updates internal data structures,
                // and reports OnNewConnection() callback
                ret = transport->AcceptWebTransportConnection(cnx, bytes, length, stream_ctx);
                if (ret != 0) {
                    QUICR_LOGGER_ERROR(
                      transport->logger, "DefaultWT: Failed to accept WebTransport connection {}", conn_id);
                }
            }
            break;

        case picohttp_callback_connect_refused:
            QUICR_LOGGER_WARN(transport->logger, "DefaultWT: {} for connection {}", WtEventToString(wt_event), conn_id);
            if (auto connection = transport->GetConnection(conn_id)) {
                transport->OnConnectionStatus(connection, TransportStatus::kDisconnected);
            }
            break;

        case picohttp_callback_connect_accepted: {
            QUICR_LOGGER_TRACE(transport->logger,
                               "DefaultWT: {} for connection {}, h3 stream {}",
                               WtEventToString(wt_event),
                               conn_id,
                               stream_ctx->stream_id);

            const auto connection = transport->GetConnection(conn_id);
            if (connection) {
                connection->InitialiseUnidirStreamId(picoquic_get_next_local_stream_id(cnx, 1));
            }
            transport->SetStatus(TransportStatus::kReady);
            transport->OnConnectionStatus(connection, TransportStatus::kReady);
            break;
        }

        case picohttp_callback_post_data:
        case picohttp_callback_post_fin: {
            // Data received on a stream - similar to picoquic_callback_stream_data in PqEventCb
            if (!stream_ctx) {
                QUICR_LOGGER_TRACE(transport->logger, "DefaultWT: {} with null stream_ctx", WtEventToString(wt_event));
                return -1;
            }

            uint64_t stream_id = stream_ctx->stream_id;
            bool is_fin = (wt_event == picohttp_callback_post_fin);

            if (is_fin) {
                QUICR_LOGGER_DEBUG(transport->logger,
                                   "DefaultWT: {} conn_id: {} stream_id: {} FIN",
                                   WtEventToString(wt_event),
                                   conn_id,
                                   stream_id);
            }

            QUICR_LOGGER_TRACE(transport->logger,
                               "DefaultWT: {} received {} bytes on stream {} for connection {}, is_fin {}",
                               WtEventToString(wt_event),
                               length,
                               stream_id,
                               conn_id,
                               is_fin);

            auto connection = GetConnCtxForWT(transport, conn_id, wt_event);
            if (!connection) {
                return -1;
            }

            /*
             * A remote-initiated stream is first seen here. WebTransport cannot hand the handle to
             * picoquic, because h3zero owns the app stream context slot, so the connection's mapping
             * is what later callbacks resolve through. A bidir stream is a request the application
             * replies on, so it needs a TX queue.
             */
            auto stream = GetStreamForWT(connection, stream_id);
            if (stream == nullptr) {
                const bool is_bidir = (stream_id & 0x2) == 0;
                stream = connection->GetOrAddStream(stream_id, is_bidir ? transport->MakeStreamTxQueue() : nullptr);
                if (is_bidir) {
                    picoquic_set_stream_priority(cnx, stream_id, 0);
                }
            }
            connection->wt_stream_to_stream[stream_id] = stream;

            // h3zero owns this context; caching it saves the send path a lookup per callback.
            if (stream->wt_stream_ctx == nullptr) {
                stream->wt_stream_ctx = stream_ctx;
            }

            // Process received data
            if (length > 0) {
                transport->OnRecvStreamBytes(connection, stream, stream_id, is_fin, std::span{ bytes, length });
            }

            if (is_fin) {
                QUICR_LOGGER_TRACE(transport->logger,
                                   "DefaultWT: {} Received FIN for connection{}, stream {}",
                                   WtEventToString(wt_event),
                                   conn_id,
                                   stream_id);

                picoquic_reset_stream_ctx(cnx, stream_id);

                stream->rx_closed = true;
                transport->OnStreamClosed(stream, StreamClosedFlag::kFin);
                if (stream->IsFullyClosed()) {
                    ClearStreamForWT(connection, stream_id);
                }
            }

            break;
        }

        case picohttp_callback_provide_data: {
            // Stack is ready to send data on a stream - similar to picoquic_callback_prepare_to_send in PqEventCb
            if (!stream_ctx) {
                QUICR_LOGGER_WARN(transport->logger, "DefaultWT: {} with null stream_ctx", WtEventToString(wt_event));
                return -1;
            }

            uint64_t stream_id = stream_ctx->stream_id;

            QUICR_LOGGER_TRACE(transport->logger,
                               "DefaultWT: {} for connection {}, h3 stream {}",
                               WtEventToString(wt_event),
                               conn_id,
                               stream_id);

            auto connection = GetConnCtxForWT(transport, conn_id, wt_event);
            if (!connection) {
                return -1;
            }

            const auto stream = connection->GetStream(stream_id);
            if (stream == nullptr) {
                QUICR_LOGGER_TRACE(
                  transport->logger, "DefaultWT: {} no stream for stream {}", WtEventToString(wt_event), stream_id);
                break;
            }

            // Check congestion
            if (picoquic_get_cwin(cnx) < kPqCcLowCwin) {
                connection->metrics.cwin_congested++;
            }

            QUICR_LOGGER_TRACE(transport->logger,
                               "DefaultWT: {} Invoking to send stream bytes on stream {}",
                               WtEventToString(wt_event),
                               length,
                               stream_id);

            // Send stream bytes - this will call picoquic_provide_stream_data_buffer internally
            transport->SendStreamBytes(connection, stream, bytes, length);
            break;
        }

        case picohttp_callback_post_datagram: {
            // Datagram received
            QUICR_LOGGER_TRACE(transport->logger,
                               "DefaultWT: {} received {} bytes for connection {}",
                               WtEventToString(wt_event),
                               length,
                               conn_id);

            if (auto connection = GetConnCtxForWT(transport, conn_id, wt_event)) {
                transport->OnRecvDatagram(connection, bytes, length);
            }
            break;
        }

        case picohttp_callback_provide_datagram: {
            // Stack is ready to send a datagram
            if (auto connection = GetConnCtxForWT(transport, conn_id, wt_event)) {
                connection->metrics.tx_dgram_cb++;
                transport->SendNextDatagram(connection, bytes, length);

                if (picoquic_get_cwin(cnx) < kPqCcLowCwin) {
                    connection->metrics.cwin_congested++;
                }
            }
            break;
        }

        case picohttp_callback_reset: {
            // Stream has been abandoned
            if (!stream_ctx) {
                QUICR_LOGGER_WARN(transport->logger, "DefaultWT: {} with null stream_ctx", WtEventToString(wt_event));
                return -1;
            }

            uint64_t stream_id = stream_ctx->stream_id;

            QUICR_LOGGER_DEBUG(transport->logger,
                               "DefaultWT: {} for stream {} on connection {}",
                               WtEventToString(wt_event),
                               stream_id,
                               conn_id);

            if (auto connection = transport->GetConnection(conn_id)) {
                if (const auto stream = GetStreamForWT(connection, stream_id)) {
                    stream->rx_closed = true;
                    transport->OnStreamClosed(stream, StreamClosedFlag::kReset);
                    if (stream->IsFullyClosed()) {
                        ClearStreamForWT(connection, stream_id);
                    }
                }
            }

            // Use picowt_reset_stream to properly reset the WebTransport stream
            picowt_reset_stream(cnx, stream_ctx, 0);

            break;
        }

        case picohttp_callback_stop_sending: {
            // Peer wants to abandon receiving on the stream
            if (!stream_ctx) {
                QUICR_LOGGER_WARN(transport->logger, "DefaultWT: {} with null stream_ctx", WtEventToString(wt_event));
                return -1;
            }

            uint64_t stream_id = stream_ctx->stream_id;

            QUICR_LOGGER_DEBUG(transport->logger,
                               "DefaultWT: {} for stream {} on connection {}",
                               WtEventToString(wt_event),
                               stream_id,
                               conn_id);

            if (auto connection = transport->GetConnection(conn_id)) {
                if (const auto stream = GetStreamForWT(connection, stream_id)) {
                    stream->MarkTxClosed();
                    transport->OnStreamClosed(stream, StreamClosedFlag::kStopSending);
                    if (stream->IsFullyClosed()) {
                        ClearStreamForWT(connection, stream_id);
                    }
                }
            }

            // Use picowt_reset_stream to properly reset the WebTransport stream
            picowt_reset_stream(cnx, stream_ctx, 0);

            break;
        }

        case picohttp_callback_free:
            // Clean up the stream
            QUICR_LOGGER_DEBUG(
              transport->logger, "DefaultWT: {} callback for connection {}", WtEventToString(wt_event), conn_id);
            break;

        case picohttp_callback_deregister: {
            // The app context has been removed from the registry.
            // Its references should be removed from streams belonging to this session.
            QUICR_LOGGER_DEBUG(
              transport->logger, "DefaultWT: {} callback for connection {}", WtEventToString(wt_event), conn_id);

            transport->DeregisterWebTransport(cnx);

            if (auto connection = transport->GetConnection(conn_id)) {
                transport->OnConnectionStatus(connection, TransportStatus::kDisconnected);
            }

            break;
        }

        default:
            return -1;
    }

    return 0;
} catch (const std::exception& e) {
    if (auto* transport = static_cast<PicoQuicTransport*>(path_app_ctx)) {
        QUICR_LOGGER_ERROR(
          transport->logger, "Unhandled exception in DefaultWebTransportCallback: {}", std::string_view(e.what()));
    }
    return -1;
} catch (...) {
    if (auto* transport = static_cast<PicoQuicTransport*>(path_app_ctx)) {
        QUICR_LOGGER_ERROR(transport->logger, "Unhandled exception in DefaultWebTransportCallback");
    }
    return -1;
}

// ALPN selector function for server to support both raw QUIC and WebTransport
static size_t
PqAlpnSelectCb(picoquic_quic_t* quic, ptls_iovec_t* list, size_t count)
{
    size_t ret = count;
    picoquic_cnx_t* cnx = quic->cnx_in_progress;

    if (cnx == NULL) {
        return -1;
    }

    // Define supported ALPNs
    const char* moq_alpn = kMoqtAlpn;
    const char* h3_alpn = "h3";
    size_t moq_len = strlen(moq_alpn);
    size_t h3_len = strlen(h3_alpn);

    void* default_callback_ctx = picoquic_get_default_callback_context(quic);

    for (size_t i = 0; i < count; i++) {
        // Access the ptls_iovec_t structure using offsets
        // Structure: { void* base; size_t len; }
        void** list_ptr = (void**)list;
        void* base = list_ptr[i * 2];            // base is first element
        size_t len = ((size_t*)list)[i * 2 + 1]; // len is second element

        // Check for MOQ ALPN (raw QUIC)
        if (len == moq_len && memcmp(base, moq_alpn, moq_len) == 0) {
            ret = i;
            // For raw QUIC, we need the PicoQuicTransport pointer, not the HTTP server parameters.
            // The transport pointer is stored in path_table[0].path_app_ctx during server setup.
            auto* server_params = static_cast<picohttp_server_parameters_t*>(default_callback_ctx);
            void* transport_ctx =
              (server_params && server_params->path_table_nb > 0) ? server_params->path_table[0].path_app_ctx : nullptr;
            picoquic_set_callback(cnx, PqEventCb, transport_ctx);
            break;
        }
        // Check for H3 ALPN
        if (len == h3_len && memcmp(base, h3_alpn, h3_len) == 0) {
            picoquic_set_callback(cnx, h3zero_callback, default_callback_ctx);
            ret = i;
            break;
        }
    }

    return ret;
}

/* ============================================================================
 * Public API methods
 * ============================================================================
 */

TransportStatus
PicoQuicTransport::Status() const
{
    return transportStatus_;
}

picoquic_quic_t*
PicoQuicTransport::CreateQuicInstance(uint64_t current_time, bool qmux)
{
    picoquic_quic_t* quic_ctx = nullptr;

    if (qmux) {
        quic_ctx = picoqmux_create(static_cast<uint32_t>(tconfig_.max_connections),
                                   config_.server_cert_file,
                                   config_.server_key_file,
                                   config_.root_trust_file,
                                   kMoqtQmuxAlpn,
                                   PqEventCb,
                                   this,
                                   nullptr,
                                   current_time,
                                   nullptr,
                                   nullptr,
                                   nullptr,
                                   0);
    } else if (is_server_mode) {
        quic_ctx = picoquic_create_and_configure(&config_, NULL, &wt_config_->server_params, current_time, NULL);

        if (quic_ctx == NULL) {
            throw TransportException(TransportError::kFailedToCreateQuicInstance);
        }

        picoquic_set_alpn_select_fn(quic_ctx, PqAlpnSelectCb);
        picoquic_use_unique_log_names(quic_ctx, 1);
    } else {
        if (serverInfo_.web_transport_options.has_value()) {
            QUICR_LOGGER_INFO(logger, "Client configured for WebTransport over QUIC");
            quic_ctx = picoquic_create_and_configure(&config_, NULL, NULL, current_time, NULL);
        } else {
            QUICR_LOGGER_INFO(logger, "Client configured for Raw QUIC");
            quic_ctx = picoquic_create_and_configure(&config_, PqEventCb, this, current_time, NULL);
        }
    }

    if (quic_ctx == NULL) {
        QUICR_LOGGER_CRITICAL(logger, "Unable to create picoquic context, check certificate and key filenames");
        throw PicoQuicException("Unable to create picoquic context");
    }

    if (!is_server_mode && !tconfig_.tls_root_trust_filename.empty()) {
        if (!quic_ctx->is_cert_store_not_empty) {
            picoquic_free(quic_ctx);
            throw InvalidConfigException("No trusted certificates loaded from TLS root trust file '" +
                                         tconfig_.tls_root_trust_filename + "': missing, malformed, or unsupported");
        }
        picoquic_set_client_cert_verification_policy(quic_ctx, 1);
    } else if (!is_server_mode && qmux) {
        picoquic_set_null_verifier(quic_ctx);
    }

    if (!qmux) {
        picoquic_congestion_algorithm_t* selected_algorithm;
        switch (tconfig_.congestion_control) {
            case CongestionControl::kBbr:
                selected_algorithm = picoquic_bbr_algorithm;
                break;
            case CongestionControl::kC4:
                selected_algorithm = c4_algorithm;
                break;
            case CongestionControl::kCubic:
                selected_algorithm = picoquic_cubic_algorithm;
                break;
            case CongestionControl::kNewReno:
                selected_algorithm = picoquic_newreno_algorithm;
                break;
            default:
                picoquic_free(quic_ctx);
                throw InvalidConfigException("Invalid congestion control algorithm");
        }
        picoquic_set_default_congestion_algorithm(quic_ctx, selected_algorithm);
        QUICR_LOGGER_INFO(logger,
                          "Using {} congestion control",
                          std::string_view(quic_ctx->default_congestion_alg->congestion_algorithm_id));
    }

    if (config_.enable_sslkeylog) {
        if (std::getenv("SSLKEYLOGFILE") == nullptr) {
            QUICR_LOGGER_WARN(logger, "Key log enabled but $SSLKEYLOGFILE not set");
        }
        picoquic_set_key_log_file_from_env(quic_ctx);
    }

    picoquic_set_default_handshake_timeout(quic_ctx, (tconfig_.idle_timeout_ms * 1000) / 2);
    picoquic_set_default_tp(quic_ctx, &local_tp_options_);

    // Must run after set_default_tp; WebTransport requires reset_stream_at in transport parameters.
    if (!qmux && (is_server_mode || serverInfo_.web_transport_options.has_value())) {
        picowt_set_default_transport_parameters(quic_ctx);
    }

    picoquic_set_default_idle_timeout(quic_ctx, tconfig_.idle_timeout_ms);
    picoquic_set_default_priority(quic_ctx, 2);
    picoquic_set_default_datagram_priority(quic_ctx, ToPicoquicDataPriority(128));

    if (!tconfig_.quic_qlog_path.empty()) {
        QUICR_LOGGER_INFO(logger, "Enabling qlog using '{0}' path", tconfig_.quic_qlog_path);
        picoquic_set_qlog(quic_ctx, tconfig_.quic_qlog_path.c_str());
        picoquic_set_log_level(quic_ctx, 1);
    }

    return quic_ctx;
}

std::shared_ptr<Connection>
PicoQuicTransport::Start()
{
    uint64_t current_time = picoquic_current_time();

#if 0
    if (debug) {
        debug_set_stream(stderr);
    }
#endif

    // Initialize WebTransport
    if (auto wt_ret = InitializeWebTransportContext(); wt_ret != 0) {
        QUICR_LOGGER_ERROR(logger, "Failed to initialize WebTransport");
        return nullptr;
    }

    // For servers, don't set default ALPN - will use ALPN selector function
    if (!is_server_mode) {
        // Clients use single ALPN based on transport mode
        (void)picoquic_config_set_option(&config_, picoquic_option_ALPN, GetAlpn());
    }

    (void)picoquic_config_set_option(
      &config_, picoquic_option_MAX_CONNECTIONS, std::to_string(tconfig_.max_connections).c_str());

    if (is_server_mode) {
        QUICR_LOGGER_DEBUG(logger, "Start: As Server, configuring WebTransport Path Params");

        // Store path items in the class member to ensure memory persists after Start() returns
        wt_config_->path_items = { {
          .path = wt_config_->path.c_str(),
          .path_length = wt_config_->path.size(),
          .path_callback = DefaultWebTransportCallback,
          .path_app_ctx = this,
          .connect_protocol = H3ZERO_WEBTRANSPORT_H3_PROTOCOL,
          .connect_protocol_length = sizeof(H3ZERO_WEBTRANSPORT_H3_PROTOCOL) - 1,
          .origin_validator = nullptr,
          .origin_validator_ctx = nullptr,
          .connect_error_status = 0,
        } };

        // Store server_params in class member so it persists for the ALPN callback
        // The ALPN callback uses path_table[0].path_app_ctx to get the transport pointer for raw QUIC
        memset(&wt_config_->server_params, 0, sizeof(picohttp_server_parameters_t));
        wt_config_->server_params.path_table = wt_config_->path_items.data();
        wt_config_->server_params.path_table_nb = wt_config_->path_items.size();
    }

    /*
     * TODO doc: Apparently need to set some value to send datagrams. If not set,
     *    max datagram size is zero, preventing sending of datagrams. Setting this
     *    also triggers PMTUD to run. This value will be the initial value.
     */
    picoquic_init_transport_parameters(&local_tp_options_);

    // TODO(tievens): revisit PMTU/GSO, removing this breaks some networks
    local_tp_options_.max_datagram_frame_size = 1280;
    local_tp_options_.max_idle_timeout = tconfig_.idle_timeout_ms;
    local_tp_options_.max_ack_delay = 100000;
    local_tp_options_.min_ack_delay = 1000;

    if (tconfig_.initial_max_stream_data > 0) {
        local_tp_options_.initial_max_stream_data_uni = tconfig_.initial_max_stream_data;
        local_tp_options_.initial_max_stream_data_bidi_local = tconfig_.initial_max_stream_data;
        local_tp_options_.initial_max_stream_data_bidi_remote = tconfig_.initial_max_stream_data;
    }
    local_tp_options_.initial_max_streams_bidi = tconfig_.initial_max_stream_id;
    local_tp_options_.initial_max_streams_uni = tconfig_.initial_max_stream_id;

    QUICR_LOGGER_INFO(logger, "Setting idle timeout to {}ms", tconfig_.idle_timeout_ms);

    cbNotifyQueue_.SetLimit(0);
    cbNotifyThread_ = std::thread(&PicoQuicTransport::CbNotifier, this);

    const auto shard_count = is_server_mode ? tconfig_.quic_shards : 1;
    for (std::size_t i = 0; i < shard_count; i++) {
        auto shard = std::make_unique<Shard>();
        shard->transport = this;
        shard->index = i;
        shard->quic_ctx = CreateQuicInstance(current_time);
        shards_.push_back(std::move(shard));
        // TODO: Shard should manage lifetime better and then this can go.
        auto& active_shard = *shards_.back();
        if (tconfig_.qmux_port != 0 || (!is_server_mode && serverInfo_.qmux)) {
            active_shard.qmux_ctx = CreateQuicInstance(current_time, true);
        }
        active_shard.picoquic_runner_queue.SetLimit(tconfig_.callback_queue_size);
    }

    std::ostringstream log_msg;

    if (is_server_mode) {

        QUICR_LOGGER_INFO(logger, "Starting server, listening on {}:{}", serverInfo_.host_or_ip, serverInfo_.port);
        Server();

    } else {
        QUICR_LOGGER_INFO(logger, "Connecting to server {}:{}", serverInfo_.host_or_ip, serverInfo_.port);

        if (serverInfo_.qmux || ClientLoop()) {
            return StartClient();
        }
    }

    return nullptr;
}

std::shared_ptr<Connection>
quicr::PicoQuicTransport::Connect(const TransportRemote& server)
{
    {
        std::lock_guard lock(state_mutex_);
        if (connections_.size() >= tconfig_.max_connections) {
            QUICR_LOGGER_WARN(logger,
                              "Cannot connect to {}:{}: maximum connection count ({}) reached",
                              server.host_or_ip,
                              server.port,
                              tconfig_.max_connections);
            return nullptr;
        }
    }

    auto& shard = *shards_.front();

    // Use shared state to avoid lifetime issues if timeout occurs before lambda executes
    struct SharedState
    {
        std::condition_variable cv;
        std::mutex mtx;
        std::uint64_t conn_id{ 0 };
        bool cancelled{ false };
        std::shared_ptr<PicoQuicConnection> connection;
    };
    auto state = std::make_shared<SharedState>();
    std::unique_lock lock(state->mtx);

    auto create_connection = [this, state, server, &shard]() {
        auto notify_caller = [this, state](uint64_t id) {
            std::lock_guard _(state->mtx);
            if (state->cancelled) {
                return;
            }

            // On success, notify OnNewConnection before any further network thread work.
            if (id > 1 && OnNewConnection) {
                cbNotifyQueue_.Push(
                  [callback = OnNewConnection, connection = state->connection] { callback(connection); });
            }
            state->conn_id = id;

            // Notify calling thread of connection Id
            state->cv.notify_all();
        };

        sockaddr_storage server_address;
        int ret;
        int is_name = 0;
        ret = picoquic_get_server_address(server.host_or_ip.c_str(), server.port, &server_address, &is_name);
        if (ret != 0 || server_address.ss_family == 0) {
            QUICR_LOGGER_ERROR(logger, "Failed to resolve server: {} port: {}", server.host_or_ip, server.port);
            notify_caller(1);
            return 0;
        }

        char const* sni = server.host_or_ip.c_str();

        const bool use_webtransport = server.web_transport_options.has_value();
        picoquic_cnx_t* cnx = NULL;
        if (server.qmux) {
            cnx = picoqmux_create_qmux_cnx(shard.qmux_ctx,
                                           picoquic_current_time(),
                                           1,
                                           0,
                                           sni,
                                           kMoqtQmuxAlpn,
                                           reinterpret_cast<struct sockaddr*>(&server_address));
            if (cnx == nullptr) {
                QUICR_LOGGER_ERROR(logger, "Could not create QMUX connection client context");
                notify_caller(1);
                return PICOQUIC_ERROR_DISCONNECTED;
            }
            picoquic_enable_keep_alive(cnx, tconfig_.idle_timeout_ms * 500);
            state->connection = CreateConnection(cnx, Connection::Protocol::kQmux);
            QUICR_LOGGER_INFO(
              logger, "Client connection using QMUX/TLS/TCP (ALPN: {})", std::string_view(kMoqtQmuxAlpn));
        } else if (!use_webtransport) {
            cnx = picoquic_create_cnx(shard.quic_ctx,
                                      picoquic_null_connection_id,
                                      picoquic_null_connection_id,
                                      reinterpret_cast<struct sockaddr*>(&server_address),
                                      picoquic_current_time(),
                                      0,
                                      sni,
                                      config_.alpn,
                                      1);
            if (cnx == nullptr) {
                QUICR_LOGGER_ERROR(logger, "Could not create picoquic connection client context");
                notify_caller(1);
                return PICOQUIC_ERROR_DISCONNECTED;
            }

            picoquic_set_transport_parameters(cnx, &local_tp_options_);
            picoquic_set_feedback_loss_notification(cnx, 1);
            picoquic_enable_keep_alive(cnx, tconfig_.idle_timeout_ms * 500);
            picoquic_set_callback(cnx, PqEventCb, this);

            if (auto ret = picoquic_start_client_cnx(cnx)) {
                QUICR_LOGGER_ERROR(logger, "Could not activate connection ret: {}", ret);
                notify_caller(1);
                return PICOQUIC_ERROR_DISCONNECTED;
            }

            QUICR_LOGGER_INFO(logger, "StartClient: Creating connection context");
            state->connection = CreateConnection(cnx);

        } else {
            h3zero_callback_ctx_t* h3_ctx = nullptr;
            h3zero_stream_ctx_t* control_stream_ctx = nullptr;
            uint64_t current_time = picoquic_current_time();

            ret = picowt_prepare_client_cnx(
              shard.quic_ctx, (struct sockaddr*)&server_address, &cnx, &h3_ctx, &control_stream_ctx, current_time, sni);
            if (ret != 0) {
                QUICR_LOGGER_ERROR(logger, "picowt_prepare_client_cnx failed with ret: {}", ret);
                notify_caller(1);
                return ret;
            }

            picoquic_set_transport_parameters(cnx, &local_tp_options_);
            // Must run after set_transport_parameters; picowt_prepare_client_cnx sets WT params that local_tp_options_
            // overwrites.
            picowt_set_transport_parameters(cnx);
            picoquic_set_feedback_loss_notification(cnx, 1);
            picoquic_enable_keep_alive(cnx, tconfig_.idle_timeout_ms * 500);

            // Create connection context and store per-connection WebTransport context first
            state->connection = CreateConnection(cnx, Connection::Protocol::kWebTransport);
            state->connection->wt_h3_ctx = h3_ctx;
            state->connection->wt_control_stream_ctx = control_stream_ctx;
            state->connection->wt_h3_ctx_owned = true; // Client owns this and must free it
            state->connection->wt_authority = server.host_or_ip + ":" + std::to_string(server.port);
            const auto& webtransport_path = server.web_transport_options->path;

            const auto fail_webtransport = [&](const char* message, int error) {
                QUICR_LOGGER_ERROR(logger, "{} ret: {}", std::string_view(message), error);
                CloseInternal(state->connection, AppReasonForClose::kInternalError);
                state->connection.reset();
                notify_caller(1);
                return error;
            };

            QUICR_LOGGER_INFO(logger,
                              "StartClient:Webtransport Connect: Control Stream ID: {}, "
                              "authority: {}, path: {}",
                              control_stream_ctx->stream_id,
                              state->connection->wt_authority,
                              webtransport_path);

            // Initiate the WebTransport connect
            ret = picowt_connect(cnx,
                                 h3_ctx,
                                 control_stream_ctx,
                                 state->connection->wt_authority.c_str(),
                                 webtransport_path.c_str(),
                                 DefaultWebTransportCallback,
                                 this,
                                 quicr::format("\"{}\"", std::string_view(kMoqtAlpn)).c_str());
            if (ret != 0) {
                return fail_webtransport("Failed to initiate WebTransport connect", ret);
            }

            ret = picoquic_start_client_cnx(cnx);

            if (ret != 0) {
                return fail_webtransport("Failed to initiate WebTransport client connection", ret);
            }

            picoquic_connection_id_t icid = picoquic_get_initial_cnxid(cnx);
            std::string icid_str;
            icid_str.reserve(icid.id_len * 2);
            for (uint8_t i = 0; i < icid.id_len; i++) {
                char hex_chars[3];
                snprintf(hex_chars, sizeof(hex_chars), "%02x", icid.id[i]);
                icid_str += hex_chars;
            }
            QUICR_LOGGER_INFO(logger, "WebTransport Initial connection ID: {}", icid_str);
            QUICR_LOGGER_INFO(logger,
                              "StartClient:Webtransport (after connect): Control Stream ID: {}, "
                              "authority: {}, path: {}",
                              control_stream_ctx->stream_id,
                              state->connection->wt_authority,
                              webtransport_path);
        }

        if (tconfig_.quic_priority_limit > 0) {
            QUICR_LOGGER_INFO(
              logger, "Setting priority bypass limit to {}", static_cast<int>(tconfig_.quic_priority_limit));
            picoquic_set_priority_limit_for_bypass(cnx, tconfig_.quic_priority_limit);
        } else {
            QUICR_LOGGER_INFO(logger, "No priority bypass");
        }

        notify_caller(reinterpret_cast<uint64_t>(cnx));

        return 0;
    };

    if (server.qmux) {
        if (shard.quic_network_thread_ctx != nullptr) {
            QUICR_LOGGER_ERROR(logger, "QMUX cannot open a connection on a running network thread");
            return nullptr;
        }
        lock.unlock();
        if (create_connection() != 0 || !ClientLoop()) {
            SetStatus(TransportStatus::kDisconnected);
            return nullptr;
        }
        lock.lock();
    } else {
        RunPqFunction(0, std::move(create_connection));
    }

    QUICR_LOGGER_DEBUG(logger, "Waiting for client connection context");

    if (!state->cv.wait_for(
          lock, std::chrono::milliseconds(tconfig_.idle_timeout_ms), [&state]() { return state->conn_id > 0; })) {
        state->cancelled = true;
    }

    QUICR_LOGGER_DEBUG(logger, "Got client connection context conn_id: {}", state->conn_id);
    if (state->conn_id <= 1) {
        QUICR_LOGGER_DEBUG(logger, "Client connection to {}:{} failed", server.host_or_ip, server.port);
        bool no_connections = true;
        {
            std::lock_guard state_lock(state_mutex_);
            no_connections = connections_.empty();
        }

        if (no_connections) {
            SetStatus(TransportStatus::kDisconnected);
        }
        return nullptr;
    }

    return state->connection;
}

void
PicoQuicTransport::EnqueueDatagram(const std::shared_ptr<Connection>& connection,
                                   std::shared_ptr<const std::vector<uint8_t>> bytes,
                                   const uint8_t priority,
                                   const uint32_t ttl_ms)
{
    if (connection == nullptr) {
        throw std::invalid_argument("Connection must be non-null");
    }

    QUICR_LOGGER_TRACE(
      logger, "EnqueueDatagram conn_id: {} size: {}", connection->GetID(), (bytes ? bytes->size() : 0));

    std::lock_guard<std::mutex> _(state_mutex_);

    const auto pq_conn = std::static_pointer_cast<PicoQuicConnection>(connection);

    // Datagram priority is a property of the connection, not of any one object, so only tell picoquic
    // when it actually changes rather than on every send.
    if (pq_conn->dgram_priority != priority) {
        pq_conn->dgram_priority = priority;
        picoquic_set_datagram_priority(pq_conn->pq_cnx, ToPicoquicDataPriority(priority));
    }

    ConnData cd{
        connection->GetID(),
        priority,
        StreamAction::kNoAction,
        std::move(bytes),
        static_cast<uint64_t>(clock_->Get().count()),
    };

    pq_conn->dgram_metrics.enqueued_objs++;

    bool needs_mark = false;
    {
        std::lock_guard __(*pq_conn->dgram_tx_data);

        needs_mark = pq_conn->dgram_tx_data->Empty();
        pq_conn->dgram_tx_data->Push(0 /* FIXME: Phony group number */, std::move(cd), ttl_ms, priority, 0);
    }

    if (needs_mark) {
        QueueDatagramMarkReady(pq_conn);
    }
}

bool
PicoQuicTransport::Enqueue(const std::shared_ptr<Connection>& connection,
                           const std::shared_ptr<Stream>& stream,
                           std::shared_ptr<const std::vector<uint8_t>> bytes,
                           const uint8_t priority,
                           const uint32_t ttl_ms,
                           const EnqueueFlags flags)
{
    const auto pq_connection = std::static_pointer_cast<PicoQuicConnection>(connection);
    const auto pq_stream = std::static_pointer_cast<PicoQuicStream>(stream);
    if (pq_connection == nullptr || pq_stream == nullptr || pq_stream->tx_data == nullptr ||
        stream->GetConnection() != connection) {
        throw std::invalid_argument("Connection and sendable stream must be valid");
    }

    QUICR_LOGGER_TRACE(logger,
                       "Enqueue conn_id: {} stream_id: {} size: {}",
                       pq_connection->GetID(),
                       pq_stream->GetStreamId(),
                       (bytes ? bytes->size() : 0));

    // TODO: This lock can be removed if other metrics and priority callers lock tx_mutex instead.
    std::lock_guard<std::mutex> _(state_mutex_);

    bool needs_mark = false;
    {
        std::lock_guard __(pq_stream->tx_mutex);

        // A caller-held handle outlives removal from the connection, so being open is what says the
        // stream is still writable. Queuing past that point would mark a stream active that the
        // transport has already committed to tearing down.
        if (!pq_stream->IsOpen() || pq_stream->tx_closed.load(std::memory_order_acquire)) {
            return false;
        }

        pq_stream->priority = priority; // Match object priority for next stream create

        StreamAction stream_action{ StreamAction::kNoAction };

        if (flags.close_stream) {
            if (flags.use_reset) {
                stream_action = StreamAction::kCloseStreamUseReset;
            } else {
                stream_action = StreamAction::kCloseStreamUseFin;
            }
        }

        if (flags.clear_tx_queue) {
            if (pq_stream->tx_metrics) {
                std::lock_guard metrics_lock(pq_stream->tx_metrics->mutex);
                pq_stream->tx_metrics->tx_queue_discards += pq_stream->tx_data->size();
            }
            pq_stream->tx_data->clear();
        }

        // Picoquic only re-wakes on inactive→active. If it is already pulling this stream (queued
        // bytes or a TX object in flight), further objects ride the existing prepare_to_send
        // callbacks via is_still_active.
        needs_mark = pq_stream->tx_data->empty() && pq_stream->tx_object == nullptr;

        ConnData cd{
            pq_connection->GetID(),
            priority,
            stream_action,
            std::move(bytes),
            static_cast<uint64_t>(clock_->Get().count()),
        };

        pq_stream->tx_data->push(std::move(cd), ttl_ms);
    }

    if (needs_mark) {
        QueueStreamMarkActive(pq_connection, pq_stream);
    }

    return true;
}

std::shared_ptr<const std::vector<uint8_t>>
PicoQuicTransport::Dequeue(const std::shared_ptr<Connection>& connection)
{
    std::lock_guard<std::mutex> _(state_mutex_);

    auto data = std::static_pointer_cast<PicoQuicConnection>(connection)->dgram_rx_data->Pop();
    if (data.has_value()) {
        return *data;
    }

    return {};
}

void
PicoQuicTransport::Close(const std::shared_ptr<Connection>& connection, AppReasonForClose app_reason)
{
    auto pq_conn = std::static_pointer_cast<PicoQuicConnection>(connection);
    if (!pq_conn) {
        return;
    }

    auto done = std::make_shared<std::promise<void>>();
    auto future = done->get_future();

    RunPqFunction(pq_conn->shard_idx, [=, this]() {
        CloseInternal(connection, app_reason);
        done->set_value();

        return 0;
    });

    // TODO: Maybe this timeout should be configurable?
    if (future.wait_for(std::chrono::seconds(5)) == std::future_status::timeout) {
        QUICR_LOGGER_ERROR(logger, "Timed out waiting for connection to close (conn_id={})", connection->GetID());
    }
}

void
PicoQuicTransport::CloseInternal(const std::shared_ptr<Connection>& connection, AppReasonForClose app_reason)
{
    std::unique_lock<std::mutex> lock(state_mutex_);

    if (!connection || !connections_.contains(connection->GetID())) {
        return;
    }

    const auto pq_conn = std::static_pointer_cast<PicoQuicConnection>(connection);

    /*
     * Marking a stream active is guarded by the stream still being open, and every stream below is
     * about to be marked closed, so queued stream marks take care of themselves. A queued datagram
     * mark has no such guard, so drain the queues here while this connection's picoquic context is
     * still valid.
     */
    ProcessMarkActive(*shards_.at(pq_conn->shard_idx));

    const auto streams = pq_conn->CloseStreams();

    /*
     * Only what the streams hold to send. A notification already on its way to the delegate reads
     * messages straight out of the receive buffer, which is freed with the stream itself anyway
     * once the connection lets go of it below.
     */
    for (const auto& stream : streams) {
        if (stream->tx_data) {
            std::lock_guard __(stream->tx_mutex);
            if (stream->tx_metrics) {
                std::lock_guard metrics_lock(stream->tx_metrics->mutex);
                stream->tx_metrics->tx_queue_discards += stream->tx_data->size();
            }
            stream->tx_data->clear();
            stream->tx_object = nullptr;
        }
    }

    // Clear datagram RX and TX queues
    pq_conn->dgram_rx_data->Clear();
    if (pq_conn->dgram_tx_data) {
        {
            std::lock_guard _(*pq_conn->dgram_tx_data);
            pq_conn->dgram_tx_data->Clear();
        }
    }

    /*
     * Picoquic holds a raw pointer to every stream it has seen, and the streams are destroyed once the
     * connection releases them, so every pointer has to be cleared here. A send-only WebTransport
     * stream is the exception: picowt owns that slot and stores its own context there.
     */
    for (const auto& stream : streams) {
        const auto stream_id = stream->GetStreamId();
        const bool received = stream->rx_active;

        if (received) {
            picoquic_mark_active_stream(pq_conn->pq_cnx, stream_id, 0, NULL);
        }

        if (received || pq_conn->GetProtocol() != Connection::Protocol::kWebTransport) {
            picoquic_unlink_app_stream_ctx(pq_conn->pq_cnx, stream_id);
        }

        if (received && !stream->rx_closed) {
            picoquic_reset_stream(pq_conn->pq_cnx, stream_id, 0);
        }
    }

    // Only one datagram context is per connection, if it's deleted, then the connection is to be terminated
    // TODO(trigaux): Figure out if this logic can live exclusively in Transport here instead of spread to Session.
    switch (app_reason) {
        case AppReasonForClose::kRemoteRequestClose:
            OnConnectionStatus(pq_conn, TransportStatus::kRemoteRequestClose);
            break;
        case AppReasonForClose::kIdleTimeout:
            OnConnectionStatus(pq_conn, TransportStatus::kIdleTimeout);
            break;
        case AppReasonForClose::kShutdown:
            OnConnectionStatus(pq_conn, TransportStatus::kShutdown);
            break;
        default:
            OnConnectionStatus(pq_conn, TransportStatus::kRemoteRequestClose);
            break;
    }

    // Cleanup client-owned WebTransport h3_ctx before closing connection
    // Server-side h3_ctx is managed by h3zero library and shared across connections
    if (pq_conn->wt_h3_ctx_owned && pq_conn->wt_h3_ctx) {
        QUICR_LOGGER_DEBUG(logger, "Cleaning up client-owned h3_ctx for connection {}", connection->GetID());
        // Note: h3zero_callback_delete_context may not exist in all versions
        // The h3zero library typically cleans this up automatically on connection close
        // So we just mark it as null here
        pq_conn->wt_h3_ctx = nullptr;
    }

    picoquic_close(pq_conn->pq_cnx, static_cast<uint64_t>(app_reason));

    connections_.erase(connection->GetID());
    if (!is_server_mode && connections_.empty()) {
        SetStatus(TransportStatus::kShutdown);
    }

    lock.unlock();

    if (OnConnectionClosed) {
        cbNotifyQueue_.Push([=, this] { OnConnectionClosed(connection); });
    }
}

/* ============================================================================
 * Public internal methods used by picoquic
 * ============================================================================
 */

std::shared_ptr<PicoQuicConnection>
PicoQuicTransport::GetConnection(const std::uint64_t& conn_id)
{
    // Locate the specified transport connection context
    auto it = connections_.find(conn_id);

    // If not found, return empty context
    if (it == connections_.end())
        return nullptr;

    return it->second;
}

const std::shared_ptr<PicoQuicConnection>&
PicoQuicTransport::CreateConnection(picoquic_cnx_t* pq_cnx, Connection::Protocol protocol)
{
    std::lock_guard _(state_mutex_);
    sockaddr* addr;

    // For servers, determine transport mode based on negotiated ALPN
    if (is_server_mode) {
        const char* negotiated_alpn = picoquic_tls_get_negotiated_alpn(pq_cnx);
        if (negotiated_alpn) {
            if (strcmp(negotiated_alpn, webtransport_alpn) == 0) {
                protocol = Connection::Protocol::kWebTransport;
                QUICR_LOGGER_INFO(
                  logger, "Server connection using WebTransport (ALPN: {})", std::string_view(negotiated_alpn));
            } else if (strcmp(negotiated_alpn, kMoqtQmuxAlpn) == 0) {
                protocol = Connection::Protocol::kQmux;
                QUICR_LOGGER_INFO(
                  logger, "Server connection using QMUX/TLS/TCP (ALPN: {})", std::string_view(negotiated_alpn));
            } else if (strcmp(negotiated_alpn, kMoqtAlpn) == 0) {
                protocol = Connection::Protocol::kNativeQuic;
                QUICR_LOGGER_INFO(
                  logger, "Server connection using raw QUIC (ALPN: {})", std::string_view(negotiated_alpn));
            } else {
                protocol = Connection::Protocol::kNativeQuic; // Default fallback
                QUICR_LOGGER_WARN(
                  logger, "Unknown ALPN: {}, defaulting to raw QUIC", std::string_view(negotiated_alpn));
            }
        } else {
            protocol = Connection::Protocol::kNativeQuic; // Default fallback
            QUICR_LOGGER_WARN(logger, "No ALPN negotiated, defaulting to raw QUIC");
        }
    }

    // The WebTransport client has already reserved CONNECT, but HTTP/3 still needs its unidirectional streams.
    const auto next_unidir_stream_id = !is_server_mode && protocol == Connection::Protocol::kWebTransport
                                         ? std::nullopt
                                         : std::optional{ picoquic_get_next_local_stream_id(pq_cnx, 1) };
    auto [conn_it, is_new] = connections_.try_emplace(
      reinterpret_cast<std::uint64_t>(pq_cnx),
      std::make_shared<PicoQuicConnection>(
        pq_cnx, protocol, picoquic_get_next_local_stream_id(pq_cnx, 0), next_unidir_stream_id));
    const auto& connection = conn_it->second;

    const auto* cnx_quic_ctx = picoquic_get_quic_ctx(pq_cnx);
    for (const auto& shard : shards_) {
        if (shard->quic_ctx == cnx_quic_ctx || shard->qmux_ctx == cnx_quic_ctx) {
            std::static_pointer_cast<PicoQuicConnection>(connection)->shard_idx = shard->index;
            break;
        }
    }

    picoquic_get_peer_addr(pq_cnx, &addr);
    std::memset(connection->peer_addr_text, 0, sizeof(connection->peer_addr_text));
    std::memcpy(&connection->peer_addr, addr, sizeof(connection->peer_addr));

    switch (addr->sa_family) {
        case AF_INET:
            (void)inet_ntop(AF_INET,
                            &reinterpret_cast<struct sockaddr_in*>(addr)->sin_addr,
                            /*(const void*)(&((struct sockaddr_in*)addr)->sin_addr),*/
                            connection->peer_addr_text,
                            sizeof(connection->peer_addr_text));
            connection->peer_port = ntohs(((struct sockaddr_in*)addr)->sin_port); // NOLINT (include)
            break;

        case AF_INET6:
            (void)inet_ntop(AF_INET6,
                            &reinterpret_cast<struct sockaddr_in6*>(addr)->sin6_addr,
                            /*(const void*)(&((struct sockaddr_in6*)addr)->sin6_addr), */
                            connection->peer_addr_text,
                            sizeof(connection->peer_addr_text));
            connection->peer_port = ntohs(((struct sockaddr_in6*)addr)->sin6_port);
            break;
    }

    if (is_new) {
        QUICR_LOGGER_INFO(logger, "Created new connection context for conn_id: {}", connection->GetID());

        connection->dgram_rx_data->SetLimit(tconfig_.time_queue_rx_size);
        connection->dgram_tx_data =
          std::make_shared<PriorityQueue<ConnData>>(tconfig_.time_queue_max_duration,
                                                    tconfig_.time_queue_bucket_interval,
                                                    std::make_shared<TickServiceAdaptor>(clock_),
                                                    tconfig_.time_queue_init_queue_size);
    }

    return connection;
}

PicoQuicTransport::PicoQuicTransport(const TransportRemote& server,
                                     const TransportConfig& tcfg,
                                     bool is_server_mode,
                                     std::shared_ptr<Clock> clock,
                                     std::shared_ptr<Logger> logger)
  : logger(std::move(logger))
  , is_server_mode(is_server_mode)
  , stop_(false)
  , transportStatus_(TransportStatus::kConnecting)
  , serverInfo_(server)
  , tconfig_(tcfg)
  , clock_(std::move(clock))
{
    if (tcfg.qmux_port != 0 && (!is_server_mode || tcfg.quic_shards != 1)) {
        throw InvalidConfigException("QMUX listening requires server mode with one shard");
    }
    if (server.qmux && server.web_transport_options.has_value()) {
        throw InvalidConfigException("QMUX and WebTransport are mutually exclusive");
    }
    if (server.qmux && !is_server_mode && server.port == 0) {
        throw InvalidConfigException("QMUX requires an explicit TCP port");
    }
    debug = tcfg.debug;

    picoquic_config_init(&config_);

    if (is_server_mode && tcfg.tls_cert_filename.empty()) {
        throw InvalidConfigException("Missing cert filename");
    } else if (!tcfg.tls_cert_filename.empty()) {
        (void)picoquic_config_set_option(&config_, picoquic_option_CERT, tcfg.tls_cert_filename.c_str());

        if (!tcfg.tls_key_filename.empty()) {
            (void)picoquic_config_set_option(&config_, picoquic_option_KEY, tcfg.tls_key_filename.c_str());
        } else {
            throw InvalidConfigException("Missing cert key filename");
        }
    }
    if (tcfg.ssl_keylog == true) {
        (void)picoquic_config_set_option(&config_, picoquic_option_SSLKEYLOG, "1");
    }
    if (is_server_mode && !tcfg.tls_root_trust_filename.empty()) {
        picoquic_config_clear(&config_);
        throw InvalidConfigException("TLS root trust file is not supported in server mode");
    } else if (!tcfg.tls_root_trust_filename.empty()) {
        if (picoquic_config_set_option(
              &config_, picoquic_option_ROOT_TRUST_FILE, tcfg.tls_root_trust_filename.c_str()) != 0) {
            picoquic_config_clear(&config_);
            throw InvalidConfigException("Unable to configure TLS root trust file");
        }
    }
}

PicoQuicTransport::~PicoQuicTransport()
{
    SetStatus(TransportStatus::kShuttingDown);

    // Cleanup per-connection WebTransport contexts
    // Note: h3zero library handles h3_ctx cleanup for server-side connections
    // For client connections that own their h3_ctx, cleanup is handled in Close()

    Shutdown();
}

void
PicoQuicTransport::SetStatus(TransportStatus status)
{
    transportStatus_ = status;
}

std::unique_ptr<timeq::time_queue<ConnData>>
PicoQuicTransport::MakeStreamTxQueue() const
{
    return std::make_unique<timeq::time_queue<ConnData>>(tconfig_.time_queue_max_duration,
                                                         tconfig_.time_queue_bucket_interval,
                                                         std::make_shared<TickServiceAdaptor>(clock_),
                                                         tconfig_.time_queue_init_queue_size);
}

int
PicoQuicTransport::PqRunner(Shard& shard)
{
    if (shard.picoquic_runner_queue.Empty()) {
        return 0;
    }

    // note: check before running move of optional, which is more CPU taxing when empty
    while (auto cb = shard.picoquic_runner_queue.Pop()) {
        try {
            if (auto ret = (*cb)()) {
                QUICR_LOGGER_ERROR(logger, "PQ function resulted in error: {}", ret);
                return ret;
            }
        } catch (const std::exception& e) {
            QUICR_LOGGER_ERROR(logger,
                               "Caught exception running callback via notify thread (error={}), ignoring",
                               std::string_view(e.what()));
            // TODO(tievens): Add metrics to track if this happens
        }
    }

    return 0;
}

void
PicoQuicTransport::SendNextDatagram(const std::shared_ptr<PicoQuicConnection>& connection,
                                    uint8_t* bytes_ctx,
                                    size_t max_len)
{
    if (bytes_ctx == nullptr || connection->dgram_tx_data == nullptr) {
        return;
    }

    const bool is_webtransport = connection->GetProtocol() == Connection::Protocol::kWebTransport;

    // Helper lambda to get datagram buffer based on transport mode
    auto provide_buffer = [is_webtransport, bytes_ctx](size_t length, bool more_data) -> uint8_t* {
        if (is_webtransport) {
            return h3zero_provide_datagram_buffer(bytes_ctx, length, more_data ? 1 : 0);
        } else {
            return picoquic_provide_datagram_buffer_ex(
              bytes_ctx, length, more_data ? picoquic_datagram_active_any_path : picoquic_datagram_not_active);
        }
    };

    std::lock_guard _(*connection->dgram_tx_data);

    const auto [out_data, expired] = connection->dgram_tx_data->Front();
    if (out_data.has_value()) {
        if (out_data->get().data == nullptr || out_data->get().data->size() == 0) {
            QUICR_LOGGER_ERROR(logger, "conn_id: {} datagram has ZERO data size", connection->GetID());
            connection->dgram_tx_data->Pop();
            return;
        }

        connection->dgram_metrics.tx_queue_expired += expired;

        if (out_data->get().data->size() <= max_len) {

            connection->dgram_metrics.tx_object_duration_us.AddValue(static_cast<uint64_t>(clock_->Get().count()) -
                                                                     out_data->get().tick_microseconds);
            connection->dgram_metrics.tx_dgrams_bytes += out_data->get().data->size();
            connection->dgram_metrics.tx_dgrams++;

            bool more_data = !connection->dgram_tx_data->Empty();
            uint8_t* buf = provide_buffer(out_data->get().data->size(), more_data);

            if (buf != nullptr) {
                std::memcpy(buf, out_data->get().data->data(), out_data->get().data->size());
            }

            connection->dgram_tx_data->Pop();
        } else {
            MarkDgramReady(connection);

            /* TODO(tievens): picoquic_prepare_stream_and_datagrams() appears to ignore the
             *     below unless data was sent/provided
             */
            provide_buffer(0, true);
        }
    } else {
        provide_buffer(0, false);
    }
}

void
PicoQuicTransport::SendStreamBytes(const std::shared_ptr<PicoQuicConnection>& connection,
                                   const std::shared_ptr<PicoQuicStream>& stream,
                                   uint8_t* bytes_ctx,
                                   size_t max_len)
{
    if (bytes_ctx == NULL || connection == nullptr || stream == nullptr) {
        return;
    }

    const auto stream_id = stream->GetStreamId();
    const auto conn_id = connection->GetID();
    auto& stream_ctx = *stream;

    if (stream_ctx.tx_data == nullptr) {
        QUICR_LOGGER_WARN(
          logger, "SendStreamBytes conn_id: {} stream_id: {} has no TX queue, skipping", conn_id, stream_id);
        return;
    }

    QUICR_LOGGER_TRACE(logger, "SendStreamBytes conn_id: {} stream_id: {} bytes_len: {}", conn_id, stream_id, max_len);

    uint32_t data_len = 0; /// Length of data to follow the 4 byte length
    size_t offset = 0;
    int is_still_active = 0;

    CheckCallbackDelta(stream);

    bool should_reset = false;
    defer({
        const bool empty = [&]() {
            std::lock_guard _(stream_ctx.tx_mutex);
            return stream_ctx.tx_data->empty() && stream_ctx.tx_object == nullptr;
        }();

        if (should_reset) {
            CloseStream(stream, StreamOperation::kReset);
        } else if (stream_ctx.close_on_empty && empty) {
            CloseStream(stream, StreamOperation::kFin);
        }
    });

    std::lock_guard _(stream_ctx.tx_mutex);

    if (stream_ctx.tx_closed.load(std::memory_order_acquire)) {
        return;
    }

    if (stream_ctx.tx_object == nullptr) {
        QUICR_LOGGER_TRACE(logger, "SendStreamBytes conn_id: {} stream_tx_object is nullptr", conn_id);

        auto [conn_data_opt, expired] = stream_ctx.tx_data->pop_front();

        if (expired > 0) {
            // If we expired objects, we need to reset the stream.
            stream_ctx.tx_closed.store(true, std::memory_order_release);
            if (stream_ctx.tx_metrics) {
                // Only the objects found expired missed their TTL; the reset drops the rest with them.
                std::lock_guard metrics_lock(stream_ctx.tx_metrics->mutex);
                stream_ctx.tx_metrics->tx_queue_expired += expired;
                stream_ctx.tx_metrics->tx_queue_discards += stream_ctx.tx_data->size() + conn_data_opt.has_value();
            }
            stream_ctx.tx_data->clear();
            should_reset = true;
            return;
        }

        if (!conn_data_opt.has_value()) {
            return; // empty queue, nothing to do
        }

        ConnData conn_data = std::move(*conn_data_opt);

        switch (conn_data.stream_action) {
            case StreamAction::kCloseStreamUseFin:
                stream_ctx.close_on_empty = true;
                break;
            case StreamAction::kCloseStreamUseReset:
                stream_ctx.close_on_empty = false;
                stream_ctx.close_using_reset = true;
                should_reset = true;
                break;
            case StreamAction::kNoAction:
                break;
        }

        if (conn_data.data && conn_data.data->size() > 0) {

            stream_ctx.tx_object_offset = 0;
            if (stream_ctx.tx_metrics) {
                std::lock_guard metrics_lock(stream_ctx.tx_metrics->mutex);
                stream_ctx.tx_metrics->tx_object_duration_us.AddValue(static_cast<uint64_t>(clock_->Get().count()) -
                                                                      conn_data.tick_microseconds);
            }

            if (conn_data.stream_action != StreamAction::kNoAction) {
                QUICR_LOGGER_TRACE(logger,
                                   "Object wants New Stream conn_id: {} stream_id: {}, object size: {} queue_size: {}",
                                   conn_id,
                                   stream_id,
                                   conn_data.data->size(),
                                   stream_ctx.tx_data->size());
            }

            stream_ctx.tx_object = std::move(conn_data.data);

        } else {
            picoquic_provide_stream_data_buffer(
              bytes_ctx, 0, stream_ctx.close_on_empty, not stream_ctx.tx_data->empty());
            return;
        }
    }

    data_len = stream_ctx.tx_object->size() - stream_ctx.tx_object_offset;
    offset = stream_ctx.tx_object_offset;

    if (data_len > max_len) {
        stream_ctx.tx_object_offset += max_len;
        data_len = max_len;
        is_still_active = 1;

    } else {
        stream_ctx.tx_object_offset = 0;
    }

    if (!is_still_active && !stream_ctx.tx_data->empty())
        is_still_active = 1;

    uint8_t* buf = nullptr;

    buf = picoquic_provide_stream_data_buffer(bytes_ctx, data_len, 0, is_still_active);

    if (buf == NULL) {
        // Error allocating memory to write
        QUICR_LOGGER_ERROR(logger,
                           "conn_id: {} priority: {} unable to allocate pq buffer size: {}",
                           conn_id,
                           static_cast<int>(stream_ctx.priority),
                           data_len);
        return;
    }

    // Write data
    std::memcpy(buf, stream_ctx.tx_object->data() + offset, data_len);

    if (stream_ctx.tx_object_offset == 0 && stream_ctx.tx_object != nullptr) {
        // Zero offset at this point means the object was fully sent
        stream_ctx.ResetTxObject();
    }
}

void
PicoQuicTransport::OnConnectionStatus(const std::shared_ptr<PicoQuicConnection>& connection,
                                      const TransportStatus status)
{
    if (!connection) {
        return;
    }

    QUICR_LOGGER_DEBUG(
      logger, "Connection changed conn_id: {} to status: {}", connection->GetID(), static_cast<int>(status));

    if (status == TransportStatus::kReady) {
        QUICR_LOGGER_INFO(logger, "Connection established to server {}", connection->peer_addr_text);
    }

    cbNotifyQueue_.Push([connection, status]() { connection->SetStatus(static_cast<Connection::Status>(status)); });
}

void
PicoQuicTransport::HandleNewConnection(const std::shared_ptr<PicoQuicConnection>& connection)
{
    QUICR_LOGGER_INFO(logger,
                      "New Connection {} port: {} conn_id: {}",
                      connection->peer_addr_text,
                      connection->peer_port,
                      connection->GetID());

    TransportRemote remote{
        .host_or_ip = connection->peer_addr_text,
        .port = connection->peer_port,
    };

    picoquic_enable_keep_alive(connection->pq_cnx, tconfig_.idle_timeout_ms * 500);
    picoquic_set_feedback_loss_notification(connection->pq_cnx, 1);

#if 0
    // Setup WebTransport for server connections if needed
    if (connection->GetProtocol() == Connection::API::kWebTransport) {
        if (auto wt_ret = SetupWebTransportConnection(connection->pq_cnx); wt_ret != 0) {
            QUICR_LOGGER_ERROR(logger, "Failed to setup WebTransport connection for server");
        }
    } else {
        picoquic_set_callback(connection->pq_cnx, PqEventCb, this);
    }
#endif

    if (tconfig_.quic_priority_limit > 0) {
        QUICR_LOGGER_INFO(
          logger, "Setting priority bypass limit to {}", static_cast<int>(tconfig_.quic_priority_limit));
        picoquic_set_priority_limit_for_bypass(connection->pq_cnx, tconfig_.quic_priority_limit);
    }

    if (OnNewConnection) {
        cbNotifyQueue_.Push([=, this] { OnNewConnection(connection); });
    }
}

void
PicoQuicTransport::OnRecvDatagram(const std::shared_ptr<PicoQuicConnection>& connection, uint8_t* bytes, size_t length)
try {
    if (length == 0) {
        return;
    }

    if (connection == nullptr) {
        QUICR_LOGGER_WARN(logger, "DGRAM received with NULL connection context; dropping length: {}", length);
        return;
    }

    connection->dgram_rx_data->Push(std::make_shared<const std::vector<uint8_t>>(bytes, bytes + length));
    connection->metrics.rx_dgrams++;
    connection->metrics.rx_dgrams_bytes += length;

    NotifyDgramRecv(connection);
} catch (const std::exception& e) {
    QUICR_LOGGER_ERROR(logger, "Caught exception in OnRecvDatagram. (error={})", std::string_view(e.what()));
    // TODO(tievens): Add metrics to track if this happens
}

void
PicoQuicTransport::OnRecvStreamBytes(const std::shared_ptr<PicoQuicConnection>& connection,
                                     const std::shared_ptr<PicoQuicStream>& stream_handle,
                                     uint64_t stream_id,
                                     int is_fin,
                                     std::span<const uint8_t> bytes)
try {
    // Handle application stream data
    if (bytes.empty()) {
        return;
    }

    // Handle control stream message processing for WebTransport mode
    if (connection->GetProtocol() == Connection::Protocol::kWebTransport &&
        connection->wt_control_stream_ctx != nullptr && stream_id == connection->wt_control_stream_ctx->stream_id) {

        QUICR_LOGGER_DEBUG(logger,
                           "OnRecvStreamBytes: Received data on control stream {} for conn_id={}, len={}",
                           stream_id,
                           connection->GetID(),
                           bytes.size());

        // Parse the capsule data using picowt_receive_capsule
        // This accumulates partial capsule data across multiple calls
        if (!is_fin) {
            int ret = picowt_receive_capsule(
              connection->pq_cnx, bytes.data(), bytes.data() + bytes.size(), &connection->wt_capsule);

            if (ret != 0) {
                QUICR_LOGGER_ERROR(logger,
                                   "OnRecvStreamBytes: Failed to parse capsule on control stream {} for conn_id={}",
                                   stream_id,
                                   connection->GetID());
                picowt_release_capsule(&connection->wt_capsule);
                return;
            }
        }

        // Check if capsule is fully received and stored
        if (connection->wt_capsule.h3_capsule.is_stored) {
            QUICR_LOGGER_INFO(
              logger,
              "OnRecvStreamBytes: Received capsule type={} error_code={} on control stream {} for conn_id={}",
              connection->wt_capsule.h3_capsule.capsule_type,
              connection->wt_capsule.error_code,
              stream_id,
              connection->GetID());

            if (is_fin) {
                // Mark FIN received on control stream
                connection->wt_control_stream_ctx->ps.stream_state.is_fin_received = 1;

                if (!is_server_mode) {
                    // Client: close the connection
                    QUICR_LOGGER_INFO(
                      logger,
                      "OnRecvStreamBytes: Client received control stream capsule, closing connection {}",
                      connection->GetID());
                    picoquic_close(connection->pq_cnx, 0);
                } else {
                    // Server: send FIN back on control stream if not already sent
                    if (!connection->wt_control_stream_ctx->ps.stream_state.is_fin_sent) {
                        QUICR_LOGGER_INFO(logger,
                                          "OnRecvStreamBytes: Server sending FIN on control stream {} for conn_id={}",
                                          stream_id,
                                          connection->GetID());
                        picoquic_add_to_stream(connection->pq_cnx, stream_id, NULL, 0, 1);
                    }
                    // Delete the stream prefix for this WebTransport session
                    if (connection->wt_h3_ctx != nullptr) {
                        h3zero_delete_stream_prefix(connection->pq_cnx, connection->wt_h3_ctx, stream_id);
                    }
                }

                // Release the capsule resources
                picowt_release_capsule(&connection->wt_capsule);

                // Notify the delegate that the connection is closing
                OnConnectionStatus(connection, TransportStatus::kDisconnected);
            }
        }

        return;
    }

    /*
     * A remote-initiated stream is first seen here, so it may not have an object yet. Adopting it into
     * the connection's map and handing picoquic the pointer means every later callback on this stream
     * arrives with the handle already resolved.
     */
    auto stream = stream_handle;
    if (stream == nullptr) {
        if (bytes.size() < kMinStreamBytesForSend) {
            QUICR_LOGGER_DEBUG(logger,
                               "bytes received from picoquic stream {} len: {} is too small to process stream header",
                               stream_id,
                               bytes.size());
        }

        // A peer-opened bidir stream is a request the application replies on, so it needs a TX queue.
        // QUIC stream IDs have bit 1 set to 0 for bidirectional streams.
        const bool is_bidir = (stream_id & 2) == 0;
        stream = connection->GetOrAddStream(stream_id, is_bidir ? MakeStreamTxQueue() : nullptr);
        if (is_bidir) {
            picoquic_set_stream_priority(connection->pq_cnx, stream_id, 0);
        }

        // Picowt owns the app stream context slot in WebTransport mode; that path looks the stream up
        // through the connection's WebTransport mapping instead.
        if (connection->GetProtocol() != Connection::Protocol::kWebTransport) {
            picoquic_set_app_stream_ctx(connection->pq_cnx, stream_id, stream.get());
        }
    }

    stream->rx_active = true;

    {
        std::lock_guard _(stream->rx_mutex);
        stream->rx_data.Push(bytes);
    }

    // The captured handle keeps the buffer just appended to alive until the delegate has read it.
    NotifyStreamRecv(connection, std::move(stream));
} catch (const std::exception& e) {
    QUICR_LOGGER_ERROR(logger, "Caught exception in OnRecvStreamBytes. (error={})", std::string_view(e.what()));
    // TODO(tievens): Add metrics to track if this happens
}

void
PicoQuicTransport::NotifyStreamRecv(const std::shared_ptr<PicoQuicConnection>& connection,
                                    std::shared_ptr<PicoQuicStream> stream)
{
    if (stream->rx_notify_pending.exchange(true)) {
        return; // De-duped.
    }

    cbNotifyQueue_.Push([this, connection, stream = std::move(stream)]() mutable {
        stream->rx_notify_delivering.store(true);
        defer(stream->rx_notify_delivering.store(false));

        stream->rx_notify_pending.store(false);

        /*
         * The delegate stops short of draining a stream so a burst on one does not starve the
         * others, and says when it has, earning another turn at the back of the queue. Claiming
         * that turn before giving up this one leaves the sweep no gap to reclaim the buffer in
         * while there is still something to read out of it.
         */
        if (connection->OnRecvStream(stream)) {
            NotifyStreamRecv(connection, stream);
        }
    });
}

void
PicoQuicTransport::NotifyDgramRecv(const std::shared_ptr<PicoQuicConnection>& connection)
{
    const auto& rx_data = connection->dgram_rx_data;
    if (connection->dgram_notify_pending.exchange(true)) {
        return; // De-deuped.
    }

    cbNotifyQueue_.Push([this, connection, rx_data]() mutable {
        connection->dgram_notify_pending.store(false);
        const auto queued = rx_data->Size();
        connection->OnRecvDgram();

        // If there's more to read, re-notify at the back of the queue.
        const auto remaining = rx_data->Size();
        if (remaining > 0 && remaining < queued) {
            NotifyDgramRecv(connection);
        }
    });
}

void
PicoQuicTransport::OnStreamClosed(std::shared_ptr<PicoQuicStream> stream, StreamClosedFlag flag)
{
    const auto connection = std::dynamic_pointer_cast<PicoQuicConnection>(stream->GetConnection());
    if (!connection) {
        return;
    }
    QUICR_LOGGER_DEBUG(logger, "Stream {} closed for connection {}", stream->GetStreamId(), connection->GetID());
    cbNotifyQueue_.Push([=, this, connection = std::move(connection), stream = std::move(stream)]() {
        // Let a pending read of this stream be delivered first, by re-queuing behind it.
        if (stream->rx_notify_pending.load()) {
            OnStreamClosed(stream, flag);
            return;
        }
        connection->OnStreamClosed(stream, flag);
    });
}

void
PicoQuicTransport::EmitMetrics(std::size_t shard_idx)
{
    /*
     * The connection's metrics are written only on its picoquic thread, which this is, so they are
     * copied and their period reset here. The copy travels to the delegate's thread with the report.
     */
    std::lock_guard _(state_mutex_);
    for (const auto& [conn_id, connection] : connections_) {
        if (connection->shard_idx != shard_idx) {
            continue;
        }

        const bool queue_space = cbNotifyQueue_.Size() < (tconfig_.callback_queue_size * 3) / 4;
        if (queue_space) {
            const auto sample_time = std::chrono::system_clock::now();
            const auto sample = connection->metrics;
            connection->metrics.ResetPeriod();
            connection->dgram_metrics.ResetPeriod();
            cbNotifyQueue_.Push([c = connection, sample_time, sample]() { c->OnMetricsSampled(sample_time, sample); });
        }
    }
}

void
PicoQuicTransport::RemoveClosedStreams(std::size_t shard_idx)
{
    std::lock_guard<std::mutex> _(state_mutex_);

    for (auto& [conn_id, connection] : connections_) {
        if (connection->shard_idx != shard_idx) {
            continue;
        }

        std::vector<uint64_t> drained_streams;

        for (const auto& stream : connection->GetStreams()) {
            // A stream that never received has no receive state to reclaim, and is erased by
            // whoever owns its sending. Anything a closed one still holds is the start of a
            // message whose rest will never arrive, so only a read in flight is waited on.
            if (!stream->rx_active || !stream->rx_closed || stream->RxNotifyInFlight()) {
                continue;
            }

            drained_streams.push_back(stream->GetStreamId());
        }

        /*
         * Every path that ends reading clears picoquic's pointer to the stream first, so there is
         * nothing left to unlink here. A stream still sending is left in place and only has its
         * receive state released: its send side is torn down when its owner closes it.
         */
        for (const auto stream_id : drained_streams) {
            const auto stream = connection->GetStream(stream_id);
            if (stream == nullptr) {
                continue;
            }

            if (stream->tx_data == nullptr || stream->tx_closed.load(std::memory_order_acquire)) {
                connection->RemoveStream(stream_id);
            } else {
                stream->ReleaseRxData();
            }
        }
    }
}

void
PicoQuicTransport::CheckConnsForCongestion(std::size_t shard_idx)
{
    std::lock_guard<std::mutex> _(state_mutex_);

    /*
     * A sign of congestion is when transmit queues are not being serviced (e.g., have a backlog).
     * With no congestion, queues will be close to zero in size.
     *
     * Check each queue size to determine if there is possible congestion
     */

    for (auto& [conn_id, connection] : connections_) {
        if (connection->shard_idx != shard_idx) {
            continue;
        }

        int congested_count{ 0 };
        uint16_t cwin_congested_count = connection->metrics.cwin_congested - connection->metrics.prev_cwin_congested;

        if (!connection->pq_cnx->is_qmux) {
            picoquic_path_quality_t path_quality;
            picoquic_get_path_quality(connection->pq_cnx, connection->pq_cnx->path[0]->unique_path_id, &path_quality);

            /*
             * Update metrics
             */
            connection->metrics.tx_lost_pkts = path_quality.lost;
            connection->metrics.tx_cwin_bytes.AddValue(path_quality.cwin);
            connection->metrics.tx_in_transit_bytes.AddValue(path_quality.bytes_in_transit);
            connection->metrics.tx_spurious_losses = path_quality.spurious_losses;
            connection->metrics.tx_timer_losses = path_quality.timer_losses;
            connection->metrics.rtt_us.AddValue(path_quality.rtt_sample);
            connection->metrics.srtt_us.AddValue(path_quality.rtt);
            connection->metrics.tx_rate_bps.AddValue(path_quality.pacing_rate * 8);
            connection->metrics.rx_rate_bps.AddValue(path_quality.receive_rate_estimate * 8);

            // Is CWIN congested?
            if (cwin_congested_count > 5 || (path_quality.cwin < kPqCcLowCwin && path_quality.bytes_in_transit)) {

                // congested_count++; /* TODO(tievens): DO NOT react to this right now, causing issue with low latency
                // wired networks */
            }
            connection->metrics.prev_cwin_congested = connection->metrics.cwin_congested;
        }

        // One pass over the connection's streams, reaching each stream's context through the stream.
        for (const auto& stream_handle : connection->GetStreams()) {
            auto& stream = *stream_handle;
            const auto stream_id = stream.GetStreamId();

            if (!stream.tx_data) {
                continue;
            }

            const auto tx_delayed = std::exchange(stream.tx_delayed_since_cc_check, 0);

            // Don't include control stream in delayed callbacks check. Control stream should be priority 0 or 1
            if (stream.priority >= 2 && tx_delayed > 1) {
                QUICR_LOGGER_DEBUG(logger,
                                   "CC: remote: {} port: {} conn_id: {} stream_id: {} queue_size: {}",
                                   connection->peer_addr_text,
                                   connection->peer_port,
                                   conn_id,
                                   stream_id,
                                   tx_delayed);

                congested_count++;
            }

            std::lock_guard __(stream.tx_mutex);

            auto tx_data_size = stream.tx_data->size();
            if (stream.tx_metrics) {
                std::lock_guard metrics_lock(stream.tx_metrics->mutex);
                stream.tx_metrics->tx_queue_size.AddValue(tx_data_size);
            }

            // TODO(tievens): size of TX is based on rate; adjust based on burst rates
            if (tx_data_size >= 50) {
                congested_count++;
                QUICR_LOGGER_DEBUG(logger,
                                   "CC: remote: {} port: {} conn_id: {} stream_id: {} queue_size: {}",
                                   connection->peer_addr_text,
                                   connection->peer_port,
                                   conn_id,
                                   stream_id,
                                   tx_data_size);
            }
        }

        if (cwin_congested_count &&
            connection->pq_cnx->nb_retransmission_total - connection->metrics.tx_retransmits > 2) {
            QUICR_LOGGER_DEBUG(logger,
                               "CC: remote: {} port: {} conn_id: {} retransmits increased, delta: {} total: {}",
                               connection->peer_addr_text,
                               connection->peer_port,
                               conn_id,
                               (connection->pq_cnx->nb_retransmission_total - connection->metrics.tx_retransmits),
                               connection->pq_cnx->nb_retransmission_total);

            connection->metrics.tx_retransmits = connection->pq_cnx->nb_retransmission_total;
            congested_count++;
        }

        // Act on congested
        if (congested_count) {
            connection->metrics.tx_congested++;

            connection->is_congested = true;
            QUICR_LOGGER_DEBUG(
              logger,
              "CC: conn_id: {} has streams congested. congested_count: {} retrans: {} cwin_congested: {}",
              conn_id,
              congested_count,
              connection->metrics.tx_retransmits,
              connection->metrics.cwin_congested);

        } else if (connection->is_congested) {

            if (connection->not_congested_gauge > 8) {
                // No longer congested
                connection->is_congested = false;
                connection->not_congested_gauge = 0;
                QUICR_LOGGER_DEBUG(
                  logger, "CC: conn_id: {} congested_count: {} is no longer congested.", conn_id, congested_count);
            } else {
                connection->not_congested_gauge++;
            }
        }
    }
}

/* ============================================================================
 * Private methods
 * ============================================================================
 */
picoquic_packet_loop_param_t
PicoQuicTransport::MakeThreadConfig(uint16_t listen_port,
                                    std::size_t socket_buffer_size,
                                    std::size_t shard_count,
                                    bool use_af_xdp)
{
    picoquic_packet_loop_param_t params{};
    params.local_af = PF_UNSPEC;
    params.dest_if = 0;
    params.socket_buffer_size = static_cast<int>(socket_buffer_size);
    params.do_not_use_gso = 0;
    params.use_af_xdp = use_af_xdp ? 1 : 0;
    params.extra_socket_required = 0;
    params.simulate_eio = 0;
    params.send_length_max = 0;
    params.local_port = shard_count > 1 ? 0 : listen_port;
    params.public_port = shard_count > 1 ? listen_port : 0;
    params.is_port_shared = shard_count > 1;
    params.prefer_extra_socket = shard_count > 1;
    return params;
}

void
PicoQuicTransport::Server()
{
    for (auto& shard : shards_) {
        shard->quic_network_thread_params =
          MakeThreadConfig(serverInfo_.port, tconfig_.socket_buffer_size, shards_.size(), tconfig_.use_af_xdp);

        QUICR_LOGGER_DEBUG(logger, "Starting picoquic network thread for shard {}", shard->index);
        shard->quic_network_thread_params.qmux_port = tconfig_.qmux_port;
        shard->quic_network_thread_ctx = picoquic_start_network_thread_qmux(shard->quic_ctx,
                                                                            shard->qmux_ctx,
                                                                            &shard->quic_network_thread_params,
                                                                            PqLoopCb,
                                                                            shard.get(),
                                                                            &shard->quic_loop_return_value);

        if (shard->quic_ctx == NULL || shard->quic_network_thread_ctx == NULL) {
            QUICR_LOGGER_ERROR(logger, "Failed to start picoquic network thread for shard {}", shard->index);
            SetStatus(TransportStatus::kShutdown);
            return;
        }

        // Wait for something to happen with the thread
        while (!shard->quic_network_thread_ctx->thread_is_ready && !shard->quic_network_thread_ctx->return_code) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        if (shard->quic_network_thread_ctx->return_code) {
            QUICR_LOGGER_ERROR(logger,
                               "Could not start quic network thread for shard {} error: {}",
                               shard->index,
                               shard->quic_network_thread_ctx->return_code);
            SetStatus(TransportStatus::kShutdown);
            return;
        }
    }
}

std::shared_ptr<Connection>
PicoQuicTransport::StartClient()
{
    return Connect(serverInfo_);
}

bool
PicoQuicTransport::ClientLoop()
{
    QUICR_LOGGER_INFO(logger, "Thread client packet loop starting");

    auto& shard = *shards_[0];
    std::size_t socket_buffer_size;
#ifdef ESP_PLATFORM
    socket_buffer_size = 0x2048;
#else
    socket_buffer_size = tconfig_.socket_buffer_size;
#endif
    shard.quic_network_thread_params = MakeThreadConfig(0, socket_buffer_size, 1, tconfig_.use_af_xdp);
    shard.quic_network_thread_ctx = picoquic_start_network_thread_qmux(shard.quic_ctx,
                                                                       shard.qmux_ctx,
                                                                       &shard.quic_network_thread_params,
                                                                       PqLoopCb,
                                                                       &shard,
                                                                       &shard.quic_loop_return_value);

    if (shard.quic_ctx == nullptr || shard.quic_network_thread_ctx == nullptr) {
        QUICR_LOGGER_ERROR(logger, "Failed to create picoquic network thread");
        return false;
    }

    // Wait for something to happen with the thread
    while (!shard.quic_network_thread_ctx->thread_is_ready && !shard.quic_network_thread_ctx->return_code) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    if (shard.quic_network_thread_ctx->return_code) {
        QUICR_LOGGER_ERROR(
          logger, "Could not start client quic network thread error: {}", shard.quic_network_thread_ctx->return_code);
        return false;
    }

    QUICR_LOGGER_DEBUG(logger, "Thread client packet loop started");

    return true;
}

void
PicoQuicTransport::Shutdown()
{
    if (stop_) // Already stopped
        return;

    stop_ = true;

    std::vector<std::shared_ptr<Connection>> connections_to_close;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);

        connections_to_close.reserve(connections_.size());
        for (const auto& [_, connection] : connections_) {
            connections_to_close.push_back(connection);
        }
    }

    for (const auto& connection : connections_to_close) {
        Close(connection, AppReasonForClose::kShutdown);
    }

    for (auto& shard : shards_) {
        if (shard->quic_network_thread_ctx != NULL) {
            QUICR_LOGGER_INFO(logger, "Closing transport picoquic thread for shard {0}", shard->index);

            // Instructs the loop to stop and joins the thread. Waiting on thread_is_ready instead
            // would hang: the loop only self-terminates once the transport reaches kShutdown, and a
            // server transport does not reach it until after every network thread is gone.
            picoquic_delete_network_thread(shard->quic_network_thread_ctx);
            shard->quic_network_thread_ctx = nullptr;
        }

        shard->picoquic_runner_queue.StopWaiting();
    }

    SetStatus(TransportStatus::kShutdown);

    cbNotifyQueue_.StopWaiting();

    if (cbNotifyThread_.joinable()) {
        QUICR_LOGGER_INFO(logger, "Closing transport callback notifier thread");
        cbNotifyThread_.join();
    }

    for (auto& shard : shards_) {
        if (shard->qmux_ctx != nullptr) {
            picoquic_free(shard->qmux_ctx);
            shard->qmux_ctx = nullptr;
        }
        if (shard->quic_ctx != nullptr) {
            picoquic_free(shard->quic_ctx);
            shard->quic_ctx = nullptr;
        }
    }

    shards_.clear();

    OnNewConnection = nullptr;
    OnConnectionClosed = nullptr;

    clock_.reset();
    QUICR_LOGGER_INFO(logger, "done closing transport threads");

    picoquic_config_clear(&config_);
}

void
PicoQuicTransport::CheckCallbackDelta(const std::shared_ptr<PicoQuicStream>& stream, bool tx)
{
    if (!tx || stream == nullptr || stream->tx_data == nullptr) {
        return;
    }

    const auto current_tick =
      static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(clock_->Get()).count());

    if (stream->last_tx_tick == 0) {
        stream->last_tx_tick = current_tick;
        return;
    }

    const auto delta_ms = current_tick - stream->last_tx_tick;
    stream->last_tx_tick = current_tick;

    if (stream->tx_metrics) {
        std::lock_guard metrics_lock(stream->tx_metrics->mutex);
        stream->tx_metrics->tx_callback_ms.AddValue(delta_ms);
    }

    std::lock_guard _(stream->tx_mutex);
    if (stream->priority > 0 && delta_ms > 50 && stream->tx_data->size() >= 20) {
        if (stream->tx_metrics) {
            std::lock_guard metrics_lock(stream->tx_metrics->mutex);
            stream->tx_metrics->tx_delayed_callback++;
        }
        stream->tx_delayed_since_cc_check++;
    }
}

void
PicoQuicTransport::CbNotifier()
{
    QUICR_LOGGER_INFO(logger, "Starting transport callback notifier thread");

    while (not stop_) {
        auto cb = cbNotifyQueue_.BlockPop();
        if (cb) {
            try {
                (*cb)();
            } catch (const std::exception& e) {
                QUICR_LOGGER_ERROR(logger,
                                   "Caught exception running callback via notify thread (error={}), ignoring",
                                   std::string_view(e.what()));
                // TODO(tievens): Add metrics to track if this happens
            }
        } else {
            QUICR_LOGGER_INFO(logger, "Notify callback is NULL");
        }
    }

    QUICR_LOGGER_INFO(logger, "Done with transport callback notifier thread");
}

std::shared_ptr<Stream>
PicoQuicTransport::CreateDataStream(const std::shared_ptr<Connection>& connection,
                                    uint8_t priority,
                                    std::shared_ptr<QuicStreamTxMetrics> tx_metrics)
{
    const auto stream = CreateStreamInternal(
      connection, false /* unidirectional */, ToPicoquicDataPriority(priority), std::move(tx_metrics));

    QUICR_LOGGER_DEBUG(
      logger, "Created data stream_id: {}, pri: {}", stream->GetStreamId(), static_cast<int>(priority));

    return stream;
}

std::shared_ptr<Stream>
PicoQuicTransport::CreateControlStream(const std::shared_ptr<Connection>& connection)
{
    const auto stream = CreateStreamInternal(connection, false /* unidirectional */, 0, nullptr);

    QUICR_LOGGER_DEBUG(logger, "Created control stream_id: {}", stream->GetStreamId());

    return stream;
}

std::shared_ptr<Stream>
PicoQuicTransport::CreateRequestStream(const std::shared_ptr<Connection>& connection)
{
    const auto stream = CreateStreamInternal(connection, true /* bidirectional */, 0, nullptr);

    QUICR_LOGGER_DEBUG(logger, "Created request stream_id: {}", stream->GetStreamId());

    return stream;
}

std::shared_ptr<PicoQuicStream>
PicoQuicTransport::CreateStreamInternal(const std::shared_ptr<Connection>& connection,
                                        bool bidir,
                                        uint8_t priority,
                                        std::shared_ptr<QuicStreamTxMetrics> tx_metrics)
{
    const auto pq_conn = std::static_pointer_cast<PicoQuicConnection>(connection);
    if (!pq_conn) {
        throw PicoQuicException("Connection type must be PicoQuicConnection");
    }

    return pq_conn->AddStream(pq_conn->NextStreamId(bidir), MakeStreamTxQueue(), std::move(tx_metrics), priority);
}

bool
PicoQuicTransport::OpenStreamInPicoquic(const std::shared_ptr<PicoQuicConnection>& connection,
                                        const std::shared_ptr<PicoQuicStream>& stream)
{
    if (!stream->pending_open_priority.has_value()) {
        return true;
    }

    const auto priority = *std::exchange(stream->pending_open_priority, std::nullopt);
    const auto stream_id = stream->GetStreamId();

    int ret = 0;
    if (connection->GetProtocol() == Connection::Protocol::kWebTransport) {
        stream->wt_stream_ctx = OpenWebTransportStream(connection, stream_id);
        if (stream->wt_stream_ctx != nullptr) {
            connection->wt_stream_to_stream[stream_id] = stream;
        } else {
            ret = PICOQUIC_ERROR_UNEXPECTED_ERROR;
        }
    } else {
        ret = picoquic_set_app_stream_ctx(connection->pq_cnx, stream_id, stream.get());
    }

    if (ret == 0) {
        ret = picoquic_set_stream_priority(connection->pq_cnx, stream_id, priority);
    }

    if (ret != 0) {
        QUICR_LOGGER_ERROR(logger,
                           "Failed to open stream in picoquic (conn_id={}, stream_id={}, error={})",
                           connection->GetID(),
                           stream_id,
                           ret);
        OnStreamClosed(stream, StreamClosedFlag::kReset);
        EraseStreamState(connection, stream_id);
        return false;
    }

    QUICR_LOGGER_DEBUG(logger, "conn_id: {} opened stream_id: {}", connection->GetID(), stream_id);
    return true;
}

// Public PQ WT API doesn't let us provide a stream ID, although it's possible.
// This is a shim to apply that. Will try and add support upstream.
h3zero_stream_ctx_t*
PicoQuicTransport::OpenWebTransportStream(const std::shared_ptr<PicoQuicConnection>& connection,
                                          const std::uint64_t stream_id)
{
    if (!connection->wt_h3_ctx || !connection->wt_control_stream_ctx) {
        QUICR_LOGGER_ERROR(logger, "WebTransport context not initialized for connection {}", connection->GetID());
        return nullptr;
    }

    const auto control_stream_id = connection->wt_control_stream_ctx->stream_id;
    const std::uint64_t stream_type = (stream_id & 0x2) == 0
                                        ? static_cast<std::uint64_t>(h3zero_frame_webtransport_stream)
                                        : static_cast<std::uint64_t>(h3zero_stream_type_webtransport);

    auto* const stream_ctx = h3zero_find_or_create_stream(connection->pq_cnx, stream_id, connection->wt_h3_ctx, 1, 1);
    if (stream_ctx == nullptr) {
        return nullptr;
    }

    stream_ctx->ps.stream_state.stream_type = stream_type;
    stream_ctx->ps.stream_state.control_stream_id = control_stream_id;
    stream_ctx->path_callback = DefaultWebTransportCallback;
    stream_ctx->path_callback_ctx = this;

    std::array<std::uint8_t, 16> header{};
    const auto* const header_end = header.data() + header.size();
    auto* end = picoquic_frames_varint_encode(header.data(), header_end, stream_type);
    end = picoquic_frames_varint_encode(end, header_end, control_stream_id);

    const auto header_length = static_cast<std::size_t>(end - header.data());
    if (picoquic_add_to_stream_with_ctx(connection->pq_cnx, stream_id, header.data(), header_length, 0, stream_ctx) !=
        0) {
        h3zero_delete_stream(connection->pq_cnx, connection->wt_h3_ctx, stream_ctx);
        return nullptr;
    }

    return stream_ctx;
}

void
PicoQuicTransport::CloseStream(const std::shared_ptr<Stream>& stream, StreamOperation operation)
{
    // Holders keep handles for the life of a subgroup, so being handed one the transport has already
    // torn down is expected rather than an error.
    if (stream == nullptr || !stream->IsOpen()) {
        return;
    }
    const auto conn = std::dynamic_pointer_cast<PicoQuicConnection>(stream->GetConnection());
    if (conn == nullptr) {
        return;
    }

    const auto pq_stream = std::dynamic_pointer_cast<PicoQuicStream>(stream);
    if (!pq_stream) {
        return;
    }
    CheckCloseStream(pq_stream->GetStreamId(), is_server_mode, operation);

    // Capturing the handle keeps the stream alive until the queued function runs.
    RunPqFunction(conn->shard_idx, [=, this]() {
        CloseStream(pq_stream, operation);
        return 0;
    });
}

void
PicoQuicTransport::CloseStream(const std::shared_ptr<PicoQuicStream>& stream, StreamOperation operation)
{
    const auto connection = std::dynamic_pointer_cast<PicoQuicConnection>(stream->GetConnection());
    if (!connection) {
        return;
    }
    const auto stream_id = stream->GetStreamId();

    if (!stream->IsOpen()) {
        QUICR_LOGGER_ERROR(logger,
                           "Failed to close stream as it does not exist (conn_id={}, stream_id={})",
                           connection->GetID(),
                           stream_id);
        return;
    }

    if (!OpenStreamInPicoquic(connection, stream)) {
        return;
    }

    QUICR_LOGGER_DEBUG(logger, "conn_id: {} closing stream stream_id: {}", connection->GetID(), stream_id);

    if (operation == StreamOperation::kStopSending || operation == StreamOperation::kCancel) {
        picoquic_stop_sending(connection->pq_cnx, stream_id, 0);
    }

    if (operation == StreamOperation::kReset || operation == StreamOperation::kCancel) {
        stream->MarkTxClosed();
        if (connection->GetProtocol() == Connection::Protocol::kWebTransport) {
            if (stream->wt_stream_ctx != nullptr) {
                picowt_reset_stream(connection->pq_cnx, stream->wt_stream_ctx, 0);
            }
        } else {
            picoquic_reset_stream_ctx(connection->pq_cnx, stream_id);
            picoquic_reset_stream(connection->pq_cnx, stream_id, 0);
        }
    } else if (operation == StreamOperation::kFin) {
        stream->MarkTxClosed();
        // TODO: PQ doesn't have a method to call to FIN a stream correctly, so we FIN it in SendStreamBytes()

        // Below doesn't work correctly, results in loss of data inflight
        uint8_t empty{ 0 };
        picoquic_add_to_stream(connection->pq_cnx, stream_id, &empty, 0, 1);
    }

    if (stream->IsFullyClosed()) {
        EraseStreamState(connection, stream_id);
    }
}

void
quicr::PicoQuicTransport::QueueDeferredReply(std::function<void()>&& reply_handler)
{
    cbNotifyQueue_.Push(std::move(reply_handler));
}

void
PicoQuicTransport::EraseStreamState(const std::shared_ptr<PicoQuicConnection>& connection,
                                    const std::uint64_t stream_id)
{
    /*
     * Removing marks the stream closed under the connection's own lock, so application threads stop
     * queuing on it before picoquic's references are dropped. The returned handle keeps the stream
     * alive for the teardown below even though it is no longer registered.
     */
    const auto stream = connection->RemoveStream(stream_id);

    // Whatever is still queued will never be sent. A partly sent object was counted when it was dequeued.
    if (stream != nullptr && stream->tx_metrics) {
        std::lock_guard _(stream->tx_mutex);
        std::lock_guard metrics_lock(stream->tx_metrics->mutex);
        stream->tx_metrics->tx_queue_discards += stream->tx_data->size();
    }

    if (connection->GetProtocol() == Connection::Protocol::kWebTransport) {
        if (stream != nullptr && stream->wt_stream_ctx != nullptr && connection->wt_h3_ctx != nullptr) {
            h3zero_delete_stream(connection->pq_cnx, connection->wt_h3_ctx, stream->wt_stream_ctx);
        }

        connection->wt_stream_to_stream.erase(stream_id);
    } else if (stream != nullptr) {
        /*
         * For raw QUIC picoquic holds a raw pointer to this stream, and this is the last place that can
         * guarantee it is cleared: once the handles above go out of scope the stream is gone. Note that
         * mark_active_stream(..., 0, NULL) is not sufficient, as picoquic only rewrites the context
         * there if the stream was still marked active.
         */
        picoquic_unlink_app_stream_ctx(connection->pq_cnx, stream_id);
    }
}

void
PicoQuicTransport::RunPqFunction(std::size_t shard_idx, std::function<int()>&& function)
{
    auto& shard = *shards_.at(shard_idx);

    if (std::this_thread::get_id() == shard.thread_id.load(std::memory_order_acquire)) {
        function();
        return;
    }

    bool should_wake = shard.picoquic_runner_queue.Empty();
    shard.picoquic_runner_queue.Push(std::move(function));

    if (should_wake) {
        picoquic_wake_up_network_thread(shard.quic_network_thread_ctx);
    }
}

void
PicoQuicTransport::QueueStreamMarkActive(const std::shared_ptr<PicoQuicConnection>& connection,
                                         const std::shared_ptr<PicoQuicStream>& stream)
{
    auto& shard = *shards_.at(connection->shard_idx);

    if (std::this_thread::get_id() == shard.thread_id.load(std::memory_order_acquire)) {
        MarkStreamActive(connection, stream);
        return;
    }

    const bool should_wake = shard.stream_mark_active_queue.Empty();
    shard.stream_mark_active_queue.Push(StreamMarkActiveInfo{ .connection = connection, .stream = stream });

    if (should_wake && shard.quic_network_thread_ctx != nullptr) {
        picoquic_wake_up_network_thread(shard.quic_network_thread_ctx);
    }
}

void
PicoQuicTransport::QueueDatagramMarkReady(const std::shared_ptr<PicoQuicConnection>& connection)
{
    auto& shard = *shards_.at(connection->shard_idx);

    if (std::this_thread::get_id() == shard.thread_id.load(std::memory_order_acquire)) {
        MarkDgramReady(connection);
        return;
    }

    const bool should_wake = shard.datagram_mark_active_queue.Empty();
    shard.datagram_mark_active_queue.Push(connection);

    if (should_wake && shard.quic_network_thread_ctx != nullptr) {
        picoquic_wake_up_network_thread(shard.quic_network_thread_ctx);
    }
}

bool
PicoQuicTransport::ProcessMarkActive(Shard& shard)
{
    bool marked = false;

    if (!shard.stream_mark_active_queue.Empty()) {
        while (auto info = shard.stream_mark_active_queue.Pop()) {
            const auto connection = info->connection.lock();
            const auto stream = info->stream.lock();

            if (connection == nullptr || stream == nullptr) {
                continue;
            }

            MarkStreamActive(connection, stream);
            marked = true;
        }
    }

    if (!shard.datagram_mark_active_queue.Empty()) {
        while (auto queued = shard.datagram_mark_active_queue.Pop()) {
            if (const auto connection = queued->lock()) {
                MarkDgramReady(connection);
                marked = true;
            }
        }
    }

    return marked;
}

void
PicoQuicTransport::MarkStreamActive(const std::shared_ptr<PicoQuicConnection>& connection,
                                    const std::shared_ptr<PicoQuicStream>& stream)
{
    // A closed stream is one the transport has committed to tearing down, so it will not clear any
    // pointer we hand picoquic here.
    if (stream == nullptr || !stream->IsOpen()) {
        return;
    }

    if (!OpenStreamInPicoquic(connection, stream)) {
        return;
    }

    /*
     * For WebTransport the app stream context belongs to h3zero, so it must be passed back unchanged.
     * For raw QUIC it is our own stream, handed over as an opaque void*; the context owns the stream
     * and the transport unlinks this pointer before the stream is destroyed.
     */
    void* stream_ctx = connection->GetProtocol() == Connection::Protocol::kWebTransport
                         ? static_cast<void*>(stream->wt_stream_ctx)
                         : stream.get();

    picoquic_mark_active_stream(connection->pq_cnx, stream->GetStreamId(), 1, stream_ctx);
}

void
PicoQuicTransport::MarkDgramReady(const std::shared_ptr<PicoQuicConnection>& connection)
{
    if (connection->GetProtocol() == Connection::Protocol::kWebTransport && connection->wt_control_stream_ctx) {
        // WebTransport requires using h3zero_set_datagram_ready to set the ready_to_send_datagrams
        // flag on the stream prefix, which triggers the picohttp_callback_provide_datagram callback
        h3zero_set_datagram_ready(connection->pq_cnx, connection->wt_control_stream_ctx->stream_id);
    } else {
        // Raw QUIC mode uses picoquic_mark_datagram_ready directly
        picoquic_mark_datagram_ready(connection->pq_cnx, 1);
    }
}

const char*
PicoQuicTransport::GetAlpn() const
{
    if (serverInfo_.web_transport_options.has_value()) {
        return webtransport_alpn;
    }

    return kMoqtAlpn;
}

int
PicoQuicTransport::InitializeWebTransportContext()
{
    // For clients: only initialize if connection_api is kWebTransport
    // For servers: always initialize to support both QUIC and WebTransport connections
    if (!is_server_mode && !serverInfo_.web_transport_options.has_value()) {
        return 0; // Not WebTransport mode, nothing to do
    }

    if (!wt_config_) {
        wt_config_ = WebTransportConfig{};
        wt_config_->path = serverInfo_.web_transport_options.value_or(WebTransportOptions{}).path;
        wt_config_->path_callback = DefaultWebTransportCallback;
        wt_config_->path_app_ctx = this; // Default app context is this transport instance
    }

    return 0;
}

int
PicoQuicTransport::SetupWebTransportConnection(picoquic_cnx_t* cnx)
{
    // This function is only called for WebTransport connections (checked by caller)
    // Just verify that WebTransport config is initialized
    if (!wt_config_) {
        QUICR_LOGGER_ERROR(logger, "WebTransport config not initialized");
        return -1;
    }

    int ret = 0;
    auto conn_id = reinterpret_cast<std::uint64_t>(cnx);

    // For client connections, use proper WebTransport setup flow
    if (!is_server_mode) {
        // Get or create connection context
        auto connection = GetConnection(conn_id);
        if (!connection) {
            QUICR_LOGGER_ERROR(logger, "Failed to get connection context for client WebTransport setup");
            return -1;
        }

        picoquic_cnx_t* prepared_cnx = cnx;
        h3zero_callback_ctx_t* h3_ctx = nullptr;
        h3zero_stream_ctx_t* control_stream_ctx = nullptr;

        // Get server address for picowt_prepare_client_cnx
        sockaddr_storage server_addr;
        int is_name = 0;
        ret = picoquic_get_server_address(serverInfo_.host_or_ip.c_str(), serverInfo_.port, &server_addr, &is_name);
        if (ret != 0) {
            QUICR_LOGGER_ERROR(logger, "Failed to get server address for WebTransport");
            return ret;
        }

        uint64_t current_time = picoquic_current_time();
        const char* sni = serverInfo_.host_or_ip.c_str();

        ret = picowt_prepare_client_cnx(shards_[0]->quic_ctx,
                                        (struct sockaddr*)&server_addr,
                                        &prepared_cnx,
                                        &h3_ctx,
                                        &control_stream_ctx,
                                        current_time,
                                        sni);
        if (ret != 0) {
            QUICR_LOGGER_ERROR(logger, "picowt_prepare_client_cnx failed with ret: {}", ret);
            return ret;
        }

        // Store per-connection h3_ctx and control stream in connection context
        connection->wt_h3_ctx = h3_ctx;
        connection->wt_control_stream_ctx = control_stream_ctx;
        connection->wt_h3_ctx_owned = true; // Client owns this and must free it
        connection->wt_authority = serverInfo_.host_or_ip + ":" + std::to_string(serverInfo_.port);

        // Initiate the WebTransport connect
        ret = picowt_connect(cnx,
                             connection->wt_h3_ctx,
                             connection->wt_control_stream_ctx,
                             connection->wt_authority.c_str(),
                             wt_config_->path.c_str(),
                             DefaultWebTransportCallback,
                             this,
                             quicr::format("\"{}\"", std::string_view(kMoqtAlpn)).c_str());
        if (ret != 0) {
            QUICR_LOGGER_ERROR(logger, "Failed to initiate WebTransport connect");
            return ret;
        }

        picoquic_connection_id_t icid = picoquic_get_initial_cnxid(cnx);
        std::string icid_str;
        icid_str.reserve(icid.id_len * 2);
        for (uint8_t i = 0; i < icid.id_len; i++) {
            char hex_chars[3];
            snprintf(hex_chars, sizeof(hex_chars), "%02x", icid.id[i]);
            icid_str += hex_chars;
        }
        QUICR_LOGGER_INFO(logger, "WebTransport Initial connection ID: {}", icid_str);
        QUICR_LOGGER_INFO(
          logger, "WebTransport client connect initiated to {}:{}", serverInfo_.host_or_ip, serverInfo_.port);
    } else {
        // Server mode: h3zero_callback will create per-connection h3_ctx automatically
        // when invoked with the picohttp_server_parameters_t (set in ALPN selection).
        // We just need to set WebTransport transport parameters.

        // Set WebTransport transport parameters
        picowt_set_transport_parameters(cnx);

        QUICR_LOGGER_INFO(
          logger, "WebTransport server connection setup - h3_ctx will be created per-connection by h3zero_callback");
    }

    QUICR_LOGGER_INFO(logger, "WebTransport connection setup completed");
    return ret;
}

// Accept an incoming WebTransport connection
int
PicoQuicTransport::AcceptWebTransportConnection(picoquic_cnx_t* cnx,
                                                uint8_t* path,
                                                size_t path_length,
                                                h3zero_stream_ctx_t* stream_ctx)
{
    int ret = 0;
    auto conn_id = reinterpret_cast<std::uint64_t>(cnx);

    // Validate path parameters
    if (path != nullptr && path_length > 0) {
        std::string path_str(reinterpret_cast<char*>(path), path_length);
        QUICR_LOGGER_INFO(logger, "AcceptWebTransportConnection: received path '{}'", path_str);

        // Get the path portion (before query parameters)
        size_t query_offset = h3zero_query_offset(path, path_length);
        std::string path_only(reinterpret_cast<char*>(path), query_offset);

        // Validate the path matches the expected path
        std::string expected_path = wt_config_ ? wt_config_->path : "/relay";
        if (path_only != expected_path) {
            QUICR_LOGGER_ERROR(logger,
                               "AcceptWebTransportConnection: path '{}' does not match expected path '{}'",
                               path_only,
                               expected_path);
            return -1;
        }
        // Parse query parameters if present
        if (query_offset < path_length) {
#if QUICR_ACTIVE_LOG_LEVEL <= QUICR_LOG_DEBUG
            const uint8_t* queries = path + query_offset;
            size_t queries_length = path_length - query_offset;
            QUICR_LOGGER_DEBUG(logger,
                               "AcceptWebTransportConnection: query string '{}'",
                               std::string(reinterpret_cast<const char*>(queries), queries_length));
#endif

            // Example: Parse a "version" parameter if needed in the future
            // uint64_t version = 0;
            // if (h3zero_query_parameter_number(queries, queries_length, "version", 7, &version, 1) != 0) {
            //     QUICR_LOGGER_ERROR(logger, "AcceptWebTransportConnection: failed to parse version parameter");
            //     return -1;
            // }
        }
    } else {
        QUICR_LOGGER_INFO(logger, "AcceptWebTransportConnection: no path provided");
    }

    if (!stream_ctx || picowt_select_wt_protocol(stream_ctx, kMoqtAlpn) != 0) {
        QUICR_LOGGER_ERROR(logger, "WebTransport connection {} did not offer a supported MoQ protocol", conn_id);
        return -1;
    }

    auto& connection = CreateConnection(cnx);

    // Store the WebTransport control stream context for this connection
    // The stream_ctx parameter is the control stream for this WebTransport connection
    if (stream_ctx) {
        connection->wt_control_stream_ctx = stream_ctx;
        // Set the control stream ID in the stream context
        stream_ctx->ps.stream_state.control_stream_id = stream_ctx->stream_id;
        h3zero_callback_ctx_t* h3_ctx = (h3zero_callback_ctx_t*)picoquic_get_callback_context(cnx);

        // Store the h3_ctx in the connection context for per-connection WebTransport support
        connection->wt_h3_ctx = h3_ctx;

        // Register the stream prefix for this WebTransport session
        ret = h3zero_declare_stream_prefix(h3_ctx, stream_ctx->stream_id, DefaultWebTransportCallback, this);

        if (ret != 0) {
            QUICR_LOGGER_ERROR(
              logger,
              "AcceptWebTransportConnection: Failed to register stream prefix for WebTransport connection {}",
              conn_id);
            return ret;
        }

        QUICR_LOGGER_INFO(logger,
                          "AcceptWebTransportConnection: Registered control stream (stream_id: {}) for connection {}",
                          stream_ctx->stream_id,
                          conn_id);
    } else {
        QUICR_LOGGER_ERROR(
          logger, "AcceptWebTransportConnection: No stream context provided for WebTransport connection {}", conn_id);
        return -1;
    }

    // Set the callback on the stream context
    stream_ctx->path_callback = DefaultWebTransportCallback;
    stream_ctx->path_callback_ctx = this;

    QUICR_LOGGER_INFO(logger, "AcceptWebTransportConnection: Done accepting WebTransport connection {}", conn_id);

    HandleNewConnection(connection);
    OnConnectionStatus(connection, TransportStatus::kReady);

    return ret;
}

void
PicoQuicTransport::SetWebTransportPathCallback(const std::string& path,
                                               picohttp_post_data_cb_fn callback,
                                               void* app_ctx)
{

    if (!wt_config_) {
        wt_config_ = WebTransportConfig{};
    }

    wt_config_->path = path;
    wt_config_->path_callback = callback;
    wt_config_->path_app_ctx = app_ctx ? app_ctx : this;

    // Clear existing path items to force recreation with new settings
    wt_config_->path_items.clear();

    QUICR_LOGGER_INFO(logger,
                      "WebTransport path callback configured: path={}, callback={}",
                      path,
                      std::string_view(callback ? "custom" : "default"));
}

h3zero_stream_ctx_t*
PicoQuicTransport::CreateWebTransportStream(picoquic_cnx_t* cnx, bool is_bidir)
{
    // Get per-connection WebTransport context
    auto conn_id = reinterpret_cast<std::uint64_t>(cnx);
    auto connection = GetConnection(conn_id);
    if (!connection) {
        QUICR_LOGGER_ERROR(logger, "CreateWebTransportStream: Connection context not found for conn_id {}", conn_id);
        return nullptr;
    }
    if (connection->GetProtocol() != Connection::Protocol::kWebTransport) {
        QUICR_LOGGER_ERROR(logger, "CreateWebTransportStream called but not in WebTransport mode");
        return nullptr;
    }

    if (!connection->wt_h3_ctx) {
        QUICR_LOGGER_ERROR(
          logger, "CreateWebTransportStream: WebTransport h3_ctx not initialized for conn_id {}", conn_id);
        return nullptr;
    }

    if (!connection->wt_control_stream_ctx) {
        QUICR_LOGGER_ERROR(logger, "CreateWebTransportStream: No control stream context for conn_id {}", conn_id);
        return nullptr;
    }

    // Use picowt_create_local_stream (pico_webtransport.h:94-95)
    h3zero_stream_ctx_t* stream_ctx = picowt_create_local_stream(
      cnx, is_bidir ? 1 : 0, connection->wt_h3_ctx, connection->wt_control_stream_ctx->stream_id);

    if (stream_ctx) {
        stream_ctx->path_callback = DefaultWebTransportCallback;
        stream_ctx->path_callback_ctx = this;

        QUICR_LOGGER_DEBUG(logger,
                           "Created WebTransport {} stream: {}",
                           std::string_view(is_bidir ? "bidirectional" : "unidirectional"),
                           stream_ctx->stream_id);
    } else {
        QUICR_LOGGER_ERROR(logger,
                           "Failed to create WebTransport {} stream",
                           std::string_view(is_bidir ? "bidirectional" : "unidirectional"));
    }

    return stream_ctx;
}

int
PicoQuicTransport::SendWebTransportCloseSession(picoquic_cnx_t* cnx, uint32_t error_code, const char* error_msg)
{
    // Get per-connection WebTransport context
    auto conn_id = reinterpret_cast<std::uint64_t>(cnx);
    auto connection = GetConnection(conn_id);
    if (!connection) {
        QUICR_LOGGER_ERROR(
          logger, "SendWebTransportCloseSession: Connection context not found for conn_id {}", conn_id);
        return -1;
    }
    if (connection->GetProtocol() != Connection::Protocol::kWebTransport) {
        QUICR_LOGGER_ERROR(logger, "SendWebTransportCloseSession called but not in WebTransport mode");
        return -1;
    }

    if (!connection->wt_control_stream_ctx) {
        QUICR_LOGGER_ERROR(logger, "SendWebTransportCloseSession: No control stream context for conn_id {}", conn_id);
        return -1;
    }

    // Use picowt_send_close_session_message (pico_webtransport.h:69)
    int ret = picowt_send_close_session_message(cnx, connection->wt_control_stream_ctx, error_code, error_msg);

    if (ret == 0) {
        QUICR_LOGGER_INFO(logger,
                          "WebTransport close session sent: code={}, msg={}",
                          error_code,
                          std::string_view(error_msg ? error_msg : ""));
    } else {
        QUICR_LOGGER_ERROR(logger, "Failed to send WebTransport close session: ret={}", ret);
    }

    return ret;
}

int
PicoQuicTransport::SendWebTransportDrainSession(picoquic_cnx_t* cnx)
{
    // Get per-connection WebTransport context
    auto conn_id = reinterpret_cast<std::uint64_t>(cnx);
    auto connection = GetConnection(conn_id);
    if (!connection) {
        QUICR_LOGGER_ERROR(
          logger, "SendWebTransportDrainSession: Connection context not found for conn_id {}", conn_id);
        return -1;
    }
    if (connection->GetProtocol() != Connection::Protocol::kWebTransport) {
        QUICR_LOGGER_ERROR(logger, "SendWebTransportDrainSession called but not in WebTransport mode");
        return -1;
    }

    if (!connection->wt_control_stream_ctx) {
        QUICR_LOGGER_ERROR(logger, "SendWebTransportDrainSession: No control stream context for conn_id {}", conn_id);
        return -1;
    }

    // Use picowt_send_drain_session_message (pico_webtransport.h:72-73)
    int ret = picowt_send_drain_session_message(cnx, connection->wt_control_stream_ctx);

    if (ret == 0) {
        QUICR_LOGGER_INFO(logger, "WebTransport drain session sent");
    } else {
        QUICR_LOGGER_ERROR(logger, "Failed to send WebTransport drain session: ret={}", ret);
    }

    return ret;
}

// Public API implementation for CloseWebTransportSession
int
PicoQuicTransport::CloseWebTransportSession(const std::shared_ptr<Connection>& connection,
                                            uint32_t error_code,
                                            const char* error_msg)
{
    picoquic_cnx_t* cnx = reinterpret_cast<picoquic_cnx_t*>(connection->GetID());
    return SendWebTransportCloseSession(cnx, error_code, error_msg);
}

// Public API implementation for DrainWebTransportSession
int
PicoQuicTransport::DrainWebTransportSession(const std::shared_ptr<Connection>& connection)
{
    picoquic_cnx_t* cnx = reinterpret_cast<picoquic_cnx_t*>(connection->GetID());
    return SendWebTransportDrainSession(cnx);
}

void
PicoQuicTransport::DeregisterWebTransport(picoquic_cnx_t* cnx)
{
    // Get per-connection WebTransport context
    auto conn_id = reinterpret_cast<std::uint64_t>(cnx);
    auto connection = GetConnection(conn_id);
    if (!connection) {
        QUICR_LOGGER_WARN(logger, "DeregisterWebTransport: Connection context not found for conn_id {}", conn_id);
        return;
    }
    if (connection->GetProtocol() != Connection::Protocol::kWebTransport) {
        QUICR_LOGGER_WARN(logger, "DeregisterWebTransport called but not in WebTransport mode");
        return;
    }

    if (!connection->wt_h3_ctx || !connection->wt_control_stream_ctx) {
        QUICR_LOGGER_WARN(logger, "DeregisterWebTransport: WebTransport context already null for conn_id {}", conn_id);
        return;
    }

    // Use picowt_deregister to clean up all streams associated with this control stream
    picowt_deregister(cnx, connection->wt_h3_ctx, connection->wt_control_stream_ctx);

    // Release any accumulated capsule memory
    picowt_release_capsule(&connection->wt_capsule);

    QUICR_LOGGER_INFO(logger, "WebTransport context deregistered for conn_id {}", conn_id);

    // Clear the per-connection context
    connection->wt_control_stream_ctx = nullptr;

    // Clear WebTransport stream mappings for this session
    connection->wt_stream_to_stream.clear();

    CloseInternal(connection, AppReasonForClose::kShutdown);
}
