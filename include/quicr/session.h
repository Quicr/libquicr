// SPDX-FileCopyrightText: Copyright (c) 2024 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

#include "quicr/attributes.h"
#include "quicr/config.h"
#include "quicr/connection.h"
#include "quicr/errors.h"
#include "quicr/handlers/fetch_track_handler.h"
#include "quicr/handlers/forwarding_subscribe_track_handler.h"
#include "quicr/handlers/publish_fetch_handler.h"
#include "quicr/handlers/publish_namespace_handler.h"
#include "quicr/handlers/publish_track_handler.h"
#include "quicr/handlers/subscribe_namespace_handler.h"
#include "quicr/handlers/subscribe_track_handler.h"
#include "quicr/handlers/track_status_handler.h"
#include "quicr/messages/message.h"
#include "quicr/metrics.h"
#include "quicr/transport.h"

#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <string_view>

namespace quicr {

    class Logger;
    struct Request;

    /**
     * @brief MoQ Session endpoint supporting connection-explicit operations
     *
     * @details Unified MoQ transport endpoint that operates in either client or server mode depending on
     *   configuration. `Client` provides the single-connection convenience API for outbound clients.
     */
    class Session
      : public Connection::Delegate
      , public std::enable_shared_from_this<Session>
    {
        static constexpr std::size_t kControlMessageBufferSize = 4096;

      public:
        /**
         * @brief Status of the transport
         */
        enum class Status : uint8_t
        {
            kReady = 0,        ///< Setup is complete and the session is ready.
            kNotReady,         ///< Session is not ready for protocol operations.
            kInternalError,    ///< Session encountered an internal failure.
            kInvalidParams,    ///< Session configuration or peer parameters are invalid.
            kConnecting,       ///< Underlying connection establishment is in progress.
            kDisconnecting,    ///< Session teardown is in progress.
            kNotConnected,     ///< No active underlying connection exists.
            kFailedToConnect,  ///< Underlying connection establishment failed.
            kPendingPeerSetup, ///< Local setup was sent and peer setup is still pending.
        };

        /**
         * @brief Unified callback interface for client and server session events
         *
         * @details Session mode determines which callbacks can be invoked.
         *
         *      Callbacks that answer an inbound request return a `Reply`, which carries either the response
         *      or a reason code for rejecting it. The session sends the protocol message from that reply and
         *      correlates it with the request itself, so there is nothing further for the application to call
         *      and no request identifier for it to keep.
         *
         *      Return a value to accept, or an `Unexpected<Error<E>>` holding a reason code, optional reason
         *      string, and optional redirect to reject. A `Reply<void, E>` accepts by returning `{}`.
         *
         *      An answer that cannot be given straight away is deferred with `Reply::Defer()`. Its producer is
         *      called on the session's message-handling thread and must start, rather than perform, slow work there.
         *      When that work completes, invoking the supplied completion callback marshals the response back to the
         *      transport notification thread.
         *
         *      Callbacks are invoked on the transport notify thread, which also carries stream and connection
         *      events, so an immediate reply must return promptly; anything slow belongs in a deferred one. Each
         *      reply is answered exactly once. The transport catches exceptions that escape the producer while it
         *      is invoked or the continuation after it is queued; either case can leave the request unanswered until
         *      the peer times it out. Exceptions on an application-created worker thread remain the application's
         *      responsibility.
         *
         *      A callback that is not overridden keeps its default, given per method below.
         */
        struct Callbacks
        {
            virtual ~Callbacks() = default;

            /**
             * @brief Callback on receipt of the peer's SETUP message
             *
             * @details Returning an error disconnects the session.
             *
             * @param session The session receiving SETUP
             * @param setup_attributes Peer setup attributes received
             * @return Success to continue setup, or an error that disconnects the session.
             */
            virtual Expected<void, Error<ErrorCode>> SetupReceived(const std::shared_ptr<Session>& session,
                                                                   const SetupAttributes& setup_attributes);

            /**
             * @brief Notify that a QUIC stream closed.
             * @param stream_id Identifier of the closed stream.
             * @param flag Event that closed the stream direction.
             *
             * TODO: Replace with notion of Subgroup ending instead
             */
            virtual void OnStreamClosed(std::uint64_t stream_id, StreamClosedFlag flag);

            /**
             * @brief Callback notification for status/state change
             *
             * @details Callback notification indicates state change of connection, such as disconnected. May be
             *      invoked in either client or server mode.
             *
             * @param session The session whose status changed
             * @param status Changed Status value
             */
            virtual void StatusChanged(const std::shared_ptr<Session>& session, Status status);

            /**
             * @brief Notification callback to provide sampled connection metrics
             *
             * @details Invoked every `Config::metrics_sample_ms` in either client or server mode. The period based
             *      metrics reset after this callback, so a value not read here is lost. Per track metrics for the same
             *      period follow this call, via `PublishTrackHandler::MetricsSampled` and
             *      `SubscribeTrackHandler::MetricsSampled`, sharing the same `last_sample_time`.
             *
             *      Invoked on the transport notify thread, which also carries stream and connection events. Return
             *      promptly; a slow implementation backs the queue up and other notifications are dropped to make room.
             *
             * @param session The session the metrics belong to
             * @param metrics Copy of the connection metrics for the sample period
             */
            virtual void MetricsSampled(const std::shared_ptr<Session>& session, const ConnectionMetrics& metrics);

            /**
             * @brief Callback notification for new publish received
             *
             * @details To accept, bind a handler in this callback using `Session::BindSubscriberTrack`
             *      and return a publish response. Defaults to rejecting with `kNotSupported`.
             *
             * @param session Session that received the request.
             * @param request Request info received.
             * @param publish_attributes Attributes of the publish
             * @param sub_ns_handler Matching subscribe namespace handler, if any
             * @return Immediate or deferred acceptance response, or rejection reason.
             */
            virtual Reply<const PublishResponse, PublishErrorCode> PublishReceived(
              const std::shared_ptr<Session>& session,
              const RequestInfo& request,
              const PublishAttributes& publish_attributes,
              std::weak_ptr<SubscribeNamespaceHandler> sub_ns_handler);

            /**
             * @brief Callback notification for announce received by subscribe namespace
             *
             * @details Client mode only. Called when a PUBLISH_NAMESPACE is received for a subscribed prefix.
             *
             * @param track_namespace Track namespace
             * @param session Session that received the request.
             * @param publish_namespace_attributes Publish announce attributes received
             * @return Immediate or deferred success, or rejection reason.
             */
            virtual Reply<void, PublishNamespaceErrorCode> PublishNamespaceReceived(
              const std::shared_ptr<Session>& session,
              const TrackNamespace& track_namespace,
              const PublishNamespaceAttributes& publish_namespace_attributes);

            /**
             * @brief Event to run on receiving a Standalone Fetch request.
             *
             * @details Defaults to rejecting with `kInternalError`, since fetch is not served unless implemented.
             *
             * @param session Session that received the request.
             * @param request Request info received.
             * @param track_full_name Track full name
             * @param attributes Fetch attributes received.
             * @return Immediate or deferred fetch response, or rejection reason.
             */
            virtual Reply<const FetchResponse, FetchErrorCode> StandaloneFetchReceived(
              const std::shared_ptr<Session>& session,
              const RequestInfo& request,
              const FullTrackName& track_full_name,
              const StandaloneFetchAttributes& attributes);

            /**
             * @brief Event to run on receiving a Joining Fetch request.
             *
             * @details Defaults to rejecting with `kInternalError`, since fetch is not served unless implemented.
             *
             * @param session Session that received the request.
             * @param request Request info received.
             * @param track_full_name Track full name
             * @param attributes Fetch attributes received.
             * @return Immediate or deferred fetch response, or rejection reason.
             */
            virtual Reply<const FetchResponse, FetchErrorCode> JoiningFetchReceived(
              const std::shared_ptr<Session>& session,
              const RequestInfo& request,
              const FullTrackName& track_full_name,
              const JoiningFetchAttributes& attributes);

            /**
             * @brief Callback notification that the peer cancelled a FETCH
             *
             * @param session Session that received the cancellation.
             * @param request Request info received.
             */
            virtual void FetchCancelReceived(const std::shared_ptr<Session>& session, const RequestInfo& request);

            /**
             * @brief Callback notification for track status message received
             *
             * @details Defaults to accepting with an empty `TrackStatusResponse`.
             *
             * @param track_full_name Track full name
             * @param session Session that received the query.
             * @return Immediate or deferred status response, or rejection reason.
             */
            virtual Reply<TrackStatusResponse, RequestErrorCode> TrackStatusReceived(
              const std::shared_ptr<Session>& session,
              const FullTrackName& track_full_name);

            /**
             * @brief Callback notification for a new subscribe received
             *
             * @details Called in both client and server mode. To serve the subscription, call
             *      `BindPublisherTrack()` inside this callback, or before completing a deferred reply.
             *      The session sends SUBSCRIBE_OK from the returned `SubscribeResponse`, unless
             *      `is_publisher_initiated` is set. Returning an error sends REQUEST_ERROR. The session
             *      does not fill in expires or track properties; put those on the response when they
             *      should be advertised. Defaults to accepting with an empty `SubscribeResponse`.
             *
             * @param session Session that received the request.
             * @param request Request info received.
             * @param track_full_name Track full name
             * @param subscribe_attributes Subscribe attributes received
             * @return Immediate or deferred subscribe response, or rejection reason.
             */
            virtual Reply<SubscribeResponse, RequestErrorCode> SubscribeReceived(
              const std::shared_ptr<Session>& session,
              const RequestInfo& request,
              const FullTrackName& track_full_name,
              const SubscribeAttributes& subscribe_attributes);

            /**
             * @brief Callback notification for new subscribe namespace received
             *
             * @details Server mode only. For an accepted reply, the session sends REQUEST_OK followed by a
             *      NAMESPACE message for each returned matching namespace. Defaults to accepting with none.
             *
             * @param prefix_namespace Track namespace prefix
             * @param session Session that received the request.
             * @param attributes Attributes received
             * @return Immediate or deferred list of already-active matching namespaces, or rejection reason.
             */
            virtual Reply<std::vector<TrackNamespace>, RequestErrorCode> SubscribeNamespaceReceived(
              const std::shared_ptr<Session>& session,
              const TrackNamespace& prefix_namespace,
              const SubscribeNamespaceAttributes& attributes);

            /**
             * @brief Callback notification for new subscribe tracks received
             *
             * @details Server mode only. The session sends REQUEST_OK for an accepted reply. Relay implementations
             *      are responsible for routing matching track publications. Defaults to accepting.
             *
             * @param prefix_namespace Track namespace prefix
             * @param session Session that received the request.
             * @param attributes Attributes received
             * @return Immediate or deferred acceptance value, or rejection reason.
             */
            virtual Reply<void, RequestErrorCode> SubscribeTracksReceived(
              const std::shared_ptr<Session>& session,
              const TrackNamespace& prefix_namespace,
              const SubscribeNamespaceAttributes& attributes);

            /**
             * @brief New group requested received by a subscription
             *
             * @details Server mode only.
             *
             * @param track_full_name Track full name
             * @param group_id Group ID requested — should be plus one of current group or zero
             * @return Immediate or deferred acknowledgment, or rejection reason.
             */
            virtual Reply<void, ErrorCode> NewGroupRequested(const FullTrackName& track_full_name,
                                                             std::uint64_t group_id);

            /**
             * @brief Callback notification for publish namespace done received
             *
             * @details Server mode only. The callback will indicate that publish namespace done has been received.
             *      The app is responsible for forwarding a copy of the publish namespace done message to the
             *      subscribe namespace connections whose prefix matches.
             *
             * @param session Session that received the notification.
             * @param request Request info received.
             */
            virtual void PublishNamespaceDoneReceived(const std::shared_ptr<Session>& session,
                                                      const RequestInfo& request);

            /**
             * @brief Callback notification for unsubscribe namespace received
             *
             * @details Server mode only.
             *
             * @param prefix_namespace Prefix namespace
             * @param session Session that received the request.
             */
            virtual void UnsubscribeNamespaceReceived(const std::shared_ptr<Session>& session,
                                                      const TrackNamespace& prefix_namespace);

            /**
             * @brief Callback notification on unsubscribe received
             *
             * @details Server mode only.
             *
             * @param session Session that received the request.
             * @param request Request info received.
             */
            virtual void UnsubscribeReceived(const std::shared_ptr<Session>& session, const RequestInfo& request);

            /**
             * @brief Callback notification on publish done received
             *
             * @details Server mode only.
             *
             * @param session Session that received the notification.
             * @param request Request info received.
             */
            virtual void PublishDoneReceived(const std::shared_ptr<Session>& session, const RequestInfo& request);
        };

        struct ClientCallbacks;
        struct ServerCallbacks;

        /**
         * @brief Control message status codes
         */
        enum class ControlMessageStatus : uint8_t
        {
            kMessageIncomplete,        ///< control message is incomplete and more data is needed
            kMessageComplete,          ///< control message is complete and stream buffer get any has complete message
            kStreamBufferCannotBeZero, ///< stream buffer cannot be zero when parsing message type
            kStreamBufferMissingType,  ///< connection context is missing message type
            kUnsupportedMessageType,   ///< Unsupported MOQT message type
        };

        /// @brief Reserved status type for stream-data parsing.
        enum class StreamDataMessageStatus : uint8_t
        {
        };

        /**
         * @brief Connection status codes
         */
        enum class ConnectionStatus : uint8_t
        {
            kNotConnected = 0, ///< No active connection.
            kConnecting,       ///< Connection establishment is in progress.
            kConnected,        ///< Connection is active.
            kIdleTimeout,      ///< Connection closed after an idle timeout.
            kClosedByRemote    ///< Connection was closed by the peer.
        };

        /**
         * @brief Connection remote information
         */
        struct ConnectionRemoteInfo
        {
            std::string ip; ///< remote IPv4/v6 address
            uint16_t port;  ///< remote port
        };

      public:
        /**
         * @brief Create a client-mode endpoint
         *
         * @param cfg MoQ Client Configuration
         * @param transport Transport retained by the session.
         * @param connection Connection retained by the session.
         * @param callbacks Callbacks retained by the session; may be null.
         * @param clock Clock retained by the session; must not be null.
         * @param logger Optional logger retained by the session.
         * @return Shared ownership of the new session.
         */
        static std::shared_ptr<Session> Create(const ClientConfig& cfg,
                                               std::shared_ptr<Transport> transport,
                                               std::shared_ptr<Connection> connection,
                                               std::shared_ptr<Callbacks> callbacks,
                                               std::shared_ptr<Clock> clock,
                                               std::shared_ptr<Logger> logger = nullptr)
        {
            return std::shared_ptr<Session>(new Session(cfg,
                                                        std::move(transport),
                                                        std::move(connection),
                                                        std::move(callbacks),
                                                        std::move(clock),
                                                        std::move(logger)));
        }

        /**
         * @brief Create a server-mode endpoint
         *
         * @param cfg MoQ Server Configuration
         * @param transport Transport retained by the session.
         * @param connection Connection retained by the session.
         * @param callbacks Callbacks retained by the session; may be null.
         * @param clock Clock retained by the session; must not be null.
         * @param logger Optional logger retained by the session.
         * @return Shared ownership of the new session.
         */
        static std::shared_ptr<Session> Create(const ServerConfig& cfg,
                                               std::shared_ptr<Transport> transport,
                                               std::shared_ptr<Connection> connection,
                                               std::shared_ptr<Callbacks> callbacks,
                                               std::shared_ptr<Clock> clock,
                                               std::shared_ptr<Logger> logger = nullptr)
        {
            return std::shared_ptr<Session>(new Session(cfg,
                                                        std::move(transport),
                                                        std::move(connection),
                                                        std::move(callbacks),
                                                        std::move(clock),
                                                        std::move(logger)));
        }

        /// @brief Destroy the session after detaching and releasing its owned state.
        virtual ~Session();

        /// @brief Return shared ownership of the session's default connection.
        /// @return Reference to the default connection handle currently retained for the session.
        std::shared_ptr<Connection> GetDefaultConnection() const noexcept;

        /// @brief Return shared ownership of the tick service used by the session.
        /// @return Reference to the tick-service handle retained for the session's lifetime.
        const std::shared_ptr<Clock>& GetTickService() const noexcept { return clock_; }

        /// @brief Return the optional logger used by the session.
        /// @return Reference to the logger handle, which may be null.
        const std::shared_ptr<Logger>& GetLogger() const noexcept { return logger_; }

        /// @brief Return the current session status.
        /// @return Atomically loaded lifecycle state.
        Status GetStatus() const noexcept { return status_.load(std::memory_order_acquire); }

        /**
         * @brief Close the underlying transport connection and detach this session as delegate.
         *
         * @note The session object and connection handle may remain alive, but no further connection callbacks
         *      are delivered to this session.
         */
        void Disconnect();

        /*===================================================================*/
        // Public API MoQ Instance API methods
        /*===================================================================*/

        /**
         * @brief Subscribe to a track
         *
         * @param track_handler Track handler to use for track related functions and callbacks
         * @pre @p track_handler must not be null.
         * @throws std::logic_error if the handler is publisher-initiated or the default connection is
         *         not ready for requests.
         */
        void SubscribeTrack(std::shared_ptr<SubscribeTrackHandler> track_handler);

        /**
         * @brief Unsubscribe track
         *
         * @param track_handler Track handler to use for track related functions and callbacks
         * @pre @p track_handler must not be null.
         */
        void UnsubscribeTrack(const std::shared_ptr<SubscribeTrackHandler>& track_handler);

        /**
         * @brief Bind a subscribe track handler to a received publish
         *
         * @details Call from `Callbacks::PublishReceived`.
         * @param request Identifier of the received publish.
         * @param publish_attributes Attributes of the received publish.
         * @param track_handler Handler to receive the publication's objects.
         * @pre @p track_handler must not be null.
         */
        void BindSubscriberTrack(const RequestInfo& request,
                                 const PublishAttributes& publish_attributes,
                                 const std::shared_ptr<SubscribeTrackHandler>& track_handler);

        /**
         * @brief Update Subscription to a track
         *
         * @param track_handler Track handler to use for track related functions and callbacks
         * @pre @p track_handler must not be null.
         */
        void UpdateTrackSubscription(std::shared_ptr<SubscribeTrackHandler> track_handler);

        /**
         * @brief Publish to a track
         *
         * @param track_handler Track handler to use for track related functions and callbacks
         * @pre @p track_handler must not be null.
         * @throws std::logic_error if the default connection is not ready for requests.
         */
        void PublishTrack(std::shared_ptr<PublishTrackHandler> track_handler);

        /**
         * @brief Unpublish track
         * @details Any non-closed subgroups will be RESET.
         * @param track_handler Track handler used when published track
         * @param completed True to finish the publication (PUBLISH_DONE), false to cancel (RESET).
         * @pre @p track_handler must not be null.
         */
        void UnpublishTrack(const std::shared_ptr<PublishTrackHandler>& track_handler, bool completed = true);

        /**
         * @brief Publish a track namespace
         *
         * @param ns_handler Handler for the PUBLISH_NAMESPACE request.
         * @pre @p ns_handler must not be null.
         * @throws std::logic_error if the default connection is not ready for requests.
         */
        void PublishNamespace(std::shared_ptr<PublishNamespaceHandler> ns_handler);

        /**
         * @brief Unpublish track namespace
         *
         * @param track_handler Published namespace handler to finish.
         * @pre @p track_handler must not be null.
         * @pre @p track_handler must retain the request stream and request identifier assigned by
         *      `PublishNamespace`.
         */
        void PublishNamespaceDone(const std::shared_ptr<PublishNamespaceHandler>& track_handler);

        /**
         * @brief Subscribe to a prefix namespace on a specific connection
         *
         * @param handler Namespace handler to subscribe with
         * @pre @p handler must not be null.
         * @throws std::logic_error if the default connection is not ready for requests.
         */
        void SubscribeNamespace(std::shared_ptr<SubscribeNamespaceHandler> handler);

        /**
         * @brief Unsubscribe from a prefix namespace on a specific connection
         *
         * @param handler Namespace handler to unsubscribe
         * @pre @p handler must not be null.
         */
        void UnsubscribeNamespace(const std::shared_ptr<SubscribeNamespaceHandler>& handler);

        /**
         * @brief Tell subscribe-namespace subscribers on this connection that a namespace is active
         *
         * @details Sends NAMESPACE on each SUBSCRIBE_NAMESPACE request stream whose prefix matches.
         *      The value on the wire is the namespace suffix relative to that prefix.
         *
         * @param track_namespace Fully qualified namespace that became active
         */
        void SendNamespace(const TrackNamespace& track_namespace);

        /**
         * @brief Tell subscribe-namespace subscribers on this connection that a namespace is no longer active
         *
         * @param track_namespace Fully qualified namespace that ended
         */
        void SendNamespaceDone(const TrackNamespace& track_namespace);

        /**
         * @brief Fetch track
         *
         * @param track_handler Track handler used for fetching
         * @pre @p track_handler must not be null.
         * @throws std::logic_error if the default connection is not ready for requests.
         */
        void FetchTrack(std::shared_ptr<FetchTrackHandler> track_handler);

        /**
         * @brief Cancel Fetch track
         *
         * @param track_handler Fetch Track handler to cancel.
         * @pre @p track_handler must not be null.
         */
        void CancelFetchTrack(std::shared_ptr<FetchTrackHandler> track_handler);

        /**
         * @brief Request track status
         *
         * @param handler Handler for this query's status and response.
         * @throws std::invalid_argument if handler is null.
         * @throws std::logic_error if the handler has a pending request or the default connection is
         *         not ready for requests.
         */
        void RequestTrackStatus(std::shared_ptr<TrackStatusHandler> handler);

        /**
         * @brief Cancel a pending track status request
         *
         * @param handler           Handler for the pending query.
         * @throws std::invalid_argument if handler is null.
         */
        void CancelTrackStatus(const std::shared_ptr<TrackStatusHandler>& handler);

        /**
         * @brief Send GOAWAY on this session's control stream.
         *
         * @param new_session_uri URI the peer should migrate to, or empty to reuse the current URI.
         * @param timeout How long the peer has to migrate before the session may be closed.
         * @param first_unprocessed_request_id Smallest peer request ID that may not have been processed.
         */
        void GoAway(const std::string& new_session_uri,
                    std::chrono::milliseconds timeout,
                    std::optional<std::uint64_t> first_unprocessed_request_id = std::nullopt);

        /**
         * @brief Send GOAWAY on one request stream.
         *
         * @param new_session_uri URI the peer should migrate to, or empty to reuse the current URI.
         * @param timeout How long the peer has to migrate before the session may be closed.
         * @param handler The handler for the request we are sending away.
         */
        void GoAway(const std::string& new_session_uri,
                    std::chrono::milliseconds timeout,
                    const std::shared_ptr<TrackHandler>& handler);

        // --BEGIN SERVER RELAY METHODS ----------------------------------------------------------------------
        /** @name Server Relay Methods
         *      Methods for relaying published content to subscribers. Server mode only.
         */
        ///@{

        /**
         * @brief Bind a server publish track handler based on a subscribe
         *
         * @details The server will create a server publish track handler based on a received subscribe. It will
         *      use this handler to send objects to the subscriber.
         *
         * @param request Information from the received subscribe.
         * @param track_handler Server publish track handler
         * @param ephemeral Indicates if persistent state tracking is needed
         * @pre @p track_handler must not be null.
         */
        void BindPublisherTrack(const RequestInfo& request,
                                const std::shared_ptr<PublishTrackHandler>& track_handler,
                                bool ephemeral = false);

        /**
         * @brief Unbind a server publish track handler
         *
         * @details Removes a server publish track handler state.
         *
         * @param src_id Connection or peering ID of the receiving publisher
         * @param track_handler Server publish track handler
         * @param send_publish_done Indicates to send publish done or not
         * @pre @p track_handler must not be null.
         * @pre @p track_handler must have a request identifier assigned by `BindPublisherTrack`.
         */
        void UnbindPublisherTrack(std::uint64_t src_id,
                                  const std::shared_ptr<PublishTrackHandler>& track_handler,
                                  bool send_publish_done = false);

        /**
         * @brief Bind a server fetch publisher track handler
         *
         * @param request The inbound FETCH request info.
         * @param track_handler The fetch publisher
         * @pre @p track_handler must not be null.
         */
        void BindFetchTrack(const RequestInfo& request, std::shared_ptr<PublishFetchHandler> track_handler);

        /**
         * @brief Unbind a server fetch publisher track handler
         *
         * @param track_handler The fetch publisher
         * @pre @p track_handler must not be null.
         * @pre @p track_handler must have a request identifier assigned by `BindFetchTrack`.
         */
        void UnbindFetchTrack(const std::shared_ptr<PublishFetchHandler>& track_handler);

        ///@}
        // --END SERVER RELAY METHODS ------------------------------------------------------------------------

      protected:
        /// @brief Default construction is disabled; use a mode-specific constructor.
        Session() = delete;

        /**
         * @brief Client mode constructor
         *
         * @param cfg MoQ Client Configuration
         * @param transport Transport retained by the session.
         * @param connection Connection retained by the session.
         * @param callbacks Callbacks retained by the session; may be null.
         * @param logger Optional logger retained by the session.
         */
        Session(const ClientConfig& cfg,
                std::shared_ptr<Transport> transport,
                std::shared_ptr<Connection> connection,
                std::shared_ptr<Callbacks> callbacks,
                std::shared_ptr<Logger> logger);

        /**
         * @brief Server mode constructor
         *
         * @param cfg MoQ Server Configuration
         * @param transport Transport retained by the session.
         * @param connection Connection retained by the session.
         * @param callbacks Callbacks retained by the session; may be null.
         * @param logger Optional logger retained by the session.
         */
        Session(const ServerConfig& cfg,
                std::shared_ptr<Transport> transport,
                std::shared_ptr<Connection> connection,
                std::shared_ptr<Callbacks> callbacks,
                std::shared_ptr<Logger> logger);

        /**
         * @brief Client mode constructor with explicit tick service
         *
         * @param cfg MoQ Instance Client Configuration
         * @param transport Transport retained by the session.
         * @param connection Connection retained by the session.
         * @param callbacks Callbacks retained by the session; may be null.
         * @param clock Shared pointer to the tick service to use
         * @param logger Optional logger retained by the session.
         */
        Session(const ClientConfig& cfg,
                std::shared_ptr<Transport> transport,
                std::shared_ptr<Connection> connection,
                std::shared_ptr<Callbacks> callbacks,
                std::shared_ptr<Clock> clock,
                std::shared_ptr<Logger> logger);

        /**
         * @brief Server mode constructor with explicit tick service
         *
         * @param cfg MoQ Server Configuration
         * @param transport Transport retained by the session.
         * @param connection Connection retained by the session.
         * @param callbacks Callbacks retained by the session; may be null.
         * @param clock Shared pointer to the tick service to use
         * @param logger Optional logger retained by the session.
         */
        Session(const ServerConfig& cfg,
                std::shared_ptr<Transport> transport,
                std::shared_ptr<Connection> connection,
                std::shared_ptr<Callbacks> callbacks,
                std::shared_ptr<Clock> clock,
                std::shared_ptr<Logger> logger);

        /**
         * @brief Handle closure of a stream delegated by the connection.
         * @param stream Closed stream and its associated request state.
         * @param flag Event that closed the stream direction.
         */
        void OnStreamClosed(const std::shared_ptr<Stream>& stream, StreamClosedFlag flag) override;

      private:
        /*===================================================================*/
        // Transport Delegate/callback functions
        /*===================================================================*/

        void OnConnectionStatus(const std::shared_ptr<Connection>& connection, Connection::Status status) override;

        bool OnRecvStream(const std::shared_ptr<Stream>& stream) override;

        void OnRecvDgram(const std::shared_ptr<Connection>& connection) override;

        void OnConnectionMetricsSampled(const std::shared_ptr<Connection>& connection,
                                        MetricsTimeStamp sample_time,

                                        const QuicConnectionMetrics& quic_connection_metrics) override;

        /*===================================================================*/
        // Private methods
        /*===================================================================*/

        void Init();

        void CheckReady(const std::shared_ptr<Connection>& connection);

        std::shared_ptr<Connection> GetConnection(std::uint64_t connection_id) const;
        std::shared_ptr<Connection> GetConnectionForStream(const std::shared_ptr<Stream>& stream) const;

        std::shared_ptr<Session> GetSharedPtr();

        bool ProcessRequestMessage(const std::shared_ptr<Connection>& connection,
                                   const std::shared_ptr<Stream>& stream,
                                   messages::ControlMessageType msg_type,
                                   BytesSpan msg_bytes);

        bool ProcessCtrlMessage(const std::shared_ptr<Connection>& connection,
                                const std::shared_ptr<Stream>& stream,
                                messages::ControlMessageType msg_type,
                                BytesSpan msg_bytes);

        void SetStatus(Status status);

        template<typename... Fields>
        void SendCtrlMsg(const std::shared_ptr<Stream>& stream, messages::ControlMessageType msg_type, Fields&&... args)
        {
            SendCtrlMsg(stream, false, msg_type, std::forward<Fields>(args)...);
        }

        template<typename... Fields>
        void SendCtrlMsg(const std::shared_ptr<Stream>& stream,
                         bool close_stream,
                         messages::ControlMessageType type,
                         Fields&&... args)
        {
            messages::Message msg = messages::Message{}.PrependType(type).ReserveLength();

            (msg.Append(args), ...);

            if (stream == nullptr) {
                throw std::logic_error("Stream cannot be null");
            }

            const auto connection = GetConnectionForStream(stream);
            if (!connection) {
                throw std::invalid_argument("Stream has no connection");
            }
            auto result =
              quic_transport_->Enqueue(connection, stream, msg.ToBytes(), 0, 0, { true, close_stream, false, false });

            if (!result) {
                // TODO: Propagate better to callers and handle more specifically. Keeping the throw for now.
                throw TransportException(TransportError::kInvalidStreamId);
            }
        }

        bool SendSetup(const std::shared_ptr<Connection>& connection, const std::string& connect_uri);

        /*===================================================================*/
        // Requests
        /*===================================================================*/

        void SendTrackStatusOk(const std::shared_ptr<Stream>& stream, const TrackStatusResponse& response);

        void SendSubscribeNamespaceOk(const std::shared_ptr<Stream>& stream);

        void SendSubscribeTracksOk(const std::shared_ptr<Stream>& stream) { SendSubscribeNamespaceOk(stream); }

        void SendPublishNamespaceOk(const std::shared_ptr<Stream>& stream) { SendSubscribeNamespaceOk(stream); }

        void SendRequestUpdateOk(const std::shared_ptr<Stream>& stream,
                                 std::optional<std::uint64_t> expires,
                                 const std::optional<messages::Location>& largest_object);

        // Prefer the above typed overloads.
        void SendRequestOk(const std::shared_ptr<Stream>& stream,
                           const messages::Parameters& params,
                           const messages::TrackExtensions& track_properties = {},
                           bool close_stream = false);

        void SendRequestUpdate(const std::shared_ptr<Stream>& stream,
                               TrackHash th,
                               std::optional<std::uint64_t> end_group_id,
                               std::uint8_t priority,
                               bool forward);

        void SendRequestError(const std::shared_ptr<Stream>& stream,
                              std::uint64_t request_id,
                              ErrorCode error,
                              std::chrono::milliseconds retry_interval,
                              const std::string& reason,
                              bool close_stream = true,
                              std::optional<Redirect> redirect = std::nullopt);

        /*===================================================================*/
        // Publish Namespace
        /*===================================================================*/

        bool SendPublishNamespace(const std::shared_ptr<Stream>& stream,
                                  std::uint64_t request_id,
                                  const TrackNamespace& track_namespace);

        /*===================================================================*/
        // Subscribe Namespace
        /*===================================================================*/

        bool SendSubscribeNamespace(const std::shared_ptr<Stream>& stream,
                                    std::uint64_t request_id,
                                    const TrackNamespace& prefix,
                                    const messages::Filter& filter,
                                    messages::ControlMessageType type);

        void SendNamespaceMessage(messages::ControlMessageType type, const TrackNamespace& track_namespace);

        /*===================================================================*/
        // Subscribe
        /*===================================================================*/

        bool SendSubscribe(const std::shared_ptr<Stream>& stream,
                           std::uint64_t request_id,
                           const FullTrackName& tfn,
                           TrackHash th,
                           std::uint8_t priority,
                           std::optional<messages::GroupOrder> group_order,
                           const messages::Filter& filter,
                           std::optional<std::chrono::milliseconds> delivery_timeout,
                           std::chrono::milliseconds rendezvous_timeout);

        void SendSubscribeOk(const std::shared_ptr<Stream>& stream,
                             std::uint64_t request_id,
                             uint64_t track_alias,
                             const SubscribeResponse& response);

        /*===================================================================*/
        // Publish
        /*===================================================================*/

        bool SendPublish(const std::shared_ptr<Stream>& stream,
                         std::uint64_t request_id,
                         const PublishAttributes& publish);

        void SendPublishDone(const std::shared_ptr<Stream>& stream,
                             std::uint64_t request_id,
                             messages::PublishDoneStatusCode status,
                             std::uint64_t stream_count,
                             const std::string& reason);

        void SendPublishOk(const std::shared_ptr<Stream>& stream, const PublishOkAttributes& attributes);

        std::optional<std::uint64_t> FindRequestIdByStream(const Stream& stream) QUICR_EXCLUDES(state_mutex_);

        bool IsCurrentRequestStream(std::uint64_t request_id, const std::shared_ptr<Stream>& stream)
          QUICR_EXCLUDES(state_mutex_);

        /*===================================================================*/
        // Track Status
        /*===================================================================*/

        void SendTrackStatus(const std::shared_ptr<Stream>& stream, std::uint64_t request_id, const FullTrackName& tfn);

        /*===================================================================*/
        // Fetch
        /*===================================================================*/

        void ResolveFetch(const std::shared_ptr<Stream>& stream, uint64_t request_id, const FetchResponse& response);

        bool SendFetch(const std::shared_ptr<Stream>& stream,
                       std::uint64_t request_id,
                       const FullTrackName& tfn,
                       std::uint8_t priority,
                       std::optional<messages::GroupOrder> group_order,
                       const messages::Location& start_location,
                       const messages::FetchEndLocation& end_location);

        void SendJoiningFetch(const std::shared_ptr<Stream>& stream,
                              std::uint64_t request_id,
                              std::uint8_t priority,
                              std::optional<messages::GroupOrder> group_order,
                              std::uint64_t joining_request_id,
                              std::uint64_t joining_start,
                              bool absolute);

        void SendFetchOk(const std::shared_ptr<Stream>& stream,
                         messages::GroupOrder publisher_default_group_order,
                         bool end_of_track,
                         messages::Location end_location);

        /*===================================================================*/
        // Other member functions
        /*===================================================================*/

        void RemoveSubscribeTrack(SubscribeTrackHandler& handler, bool remove_handler = true)
          QUICR_REQUIRES(state_mutex_);

        void CloseRequestHandler(std::uint64_t request_id, const std::shared_ptr<Stream>& stream, StreamClosedFlag flag)
          QUICR_EXCLUDES(state_mutex_);

        using RequestKey = std::pair<std::uint64_t, std::uint64_t>;

        void AddRequest(const std::shared_ptr<Request>& request) QUICR_REQUIRES(state_mutex_);

        void BindHandlerToRequest(const std::shared_ptr<Request>& request, const std::shared_ptr<TrackHandler>& handler)
          QUICR_REQUIRES(state_mutex_);

        std::shared_ptr<Request> FindRequest(const RequestKey& key) const QUICR_REQUIRES(state_mutex_);

        std::shared_ptr<Request> FindResponseRequest(const Connection& connection, std::uint64_t request_id)
          QUICR_REQUIRES(state_mutex_);

        // Get request ID for the given stream.
        std::optional<std::uint64_t> RequestIdForStream(const Stream& stream) QUICR_REQUIRES(state_mutex_);

        bool RemoveRequest(const std::shared_ptr<Request>& request) QUICR_REQUIRES(state_mutex_);

        bool UnbindHandler(const std::shared_ptr<Request>& request, TrackHandler& handler) QUICR_REQUIRES(state_mutex_);

        void RemoveTracksForConnectionClose(const std::shared_ptr<Connection>& connection);

        [[nodiscard]] uint64_t GetNextRequestID();

        /**
         * @brief Work out what a newly opened unidirectional stream carries and bind it to that
         *
         * @details Only peeks at the stream header, so it is still there to be parsed properly by
         *      whoever the stream turns out to belong to.
         *
         * @returns False if too few bytes have arrived to tell yet, or if nothing is waiting for
         *      what the stream carries, in which case it is left buffered
         */
        bool BindRecvStream(Stream& stream);

        /**
         * @name Reading a stream
         *
         * @details Each reads one message, leaving how many a stream is given in one turn to the
         *      caller, which is the only place that has to weigh it against the other streams.
         *
         * @returns True once a message has been read and the stream can be read on, false when
         *      nothing is left of it or the rest of the next message has yet to arrive
         */
        ///@{

        /// Dispatch one control message buffered on a control or request stream
        bool RecvCtrlMessage(const std::shared_ptr<Connection>& connection,
                             const std::shared_ptr<Stream>& stream,
                             bool is_request_stream);

        bool RecvSubgroupObject(Stream& stream, SubscribeTrackHandler& handler);

        bool RecvFetchObject(Stream& stream, SubscribeTrackHandler& handler);

        ///@}

        /**
         * @brief Hand a subgroup stream's bytes to a handler that passes them on rather than
         *      reading the objects in them
         *
         * @details Takes everything that has arrived, since where the objects in it begin and end
         *      does not matter to such a handler and finding out is the cost it is avoiding. Only
         *      the header is read, once, so that the handler can write an equivalent one.
         *
         * @returns False always, the stream having been taken whole
         */
        bool ForwardSubgroupBytes(Stream& stream, ForwardingSubscribeTrackHandler& handler);

        bool OnRecvSubgroup(std::uint64_t track_alias, Stream& stream);

        bool OnRecvFetch(std::uint64_t request_id, Stream& stream);

        /**
         * @brief Create a data stream for a track.
         *
         * @param handler The handler for the track.
         * @param connection The connection this stream is opened for.
         * @return Shared handle to the created stream.
         */
        std::shared_ptr<Stream> CreateStream(const std::shared_ptr<PublishTrackHandler>& handler,
                                             const std::shared_ptr<Connection>& connection);

        /**
         * @brief Send published data.
         *
         * @param connection The connection to enqueue data on.
         * @param stream Stream to send on, ignored when the flags ask for a datagram.
         * @param bytes Immutable serialized object bytes.
         * @param priority Object priority; lower values are higher priority.
         * @param ttl_ms Maximum queue lifetime in milliseconds.
         * @param flags Reliability and queue-handling options.
         * @return Transport enqueue result.
         */
        bool Enqueue(const std::shared_ptr<Connection>& connection,
                     const std::shared_ptr<Stream>& stream,
                     std::shared_ptr<const std::vector<uint8_t>> bytes,
                     const uint8_t priority,
                     const uint32_t ttl_ms,
                     const Transport::EnqueueFlags flags);

      private:
        void SetConnectionAddedCallback(
          std::function<void(const std::shared_ptr<Connection>&, const std::shared_ptr<Session>&)> callback)
        {
            connection_added_callback_ = std::move(callback);
        }

        enum class MigrationRequestType : std::uint8_t
        {
            kSubscribe,
            kPublish,
            kSubscribeNamespace,
            kPublishNamespace,
            kFetch,
        };

        struct PendingMigration
        {
            MigrationRequestType type;
            std::shared_ptr<Stream> request_stream;
        };

        struct Migration
        {
            Redirect redirect;
            std::shared_ptr<Connection> source_connection;
            std::shared_ptr<Connection> candidate_connection;
            std::map<std::uint64_t, PendingMigration> pending;
        };

        using MigrationKey = std::pair<std::uint64_t, std::optional<std::uint64_t>>;
        using MigrationMap = std::map<MigrationKey, Migration>;

        void Migrate(const std::shared_ptr<Connection>& source_connection, const Redirect& redirect);

        void StartMigrationRequests(const std::shared_ptr<Connection>& connection);

        void CompleteMigration(const std::shared_ptr<Connection>& connection,
                               std::uint64_t request_id,
                               MigrationRequestType type,
                               std::optional<std::uint64_t> received_track_alias = std::nullopt);

        bool FailMigration(const std::shared_ptr<Connection>& connection,
                           std::uint64_t request_id,
                           bool close_request_stream = true);

        bool MatchesRedirect(const TrackHandler& handler, const Redirect& redirect) const;

        MigrationMap::iterator FindMigration(const Connection& candidate) QUICR_REQUIRES(state_mutex_);

        void ResetSubgroup(const std::shared_ptr<Stream>& stream);

      private:
        mutable std::mutex connections_mutex_;
        std::map<std::uint64_t, std::shared_ptr<Connection>> connections_ QUICR_GUARDED_BY(connections_mutex_);
        MigrationMap migrations_ QUICR_GUARDED_BY(state_mutex_);
        std::shared_ptr<Connection> default_connection_ QUICR_GUARDED_BY(state_mutex_);
        std::function<void(const std::shared_ptr<Connection>&, const std::shared_ptr<Session>&)>
          connection_added_callback_;

        const std::shared_ptr<Callbacks> callbacks_;

        /**
         * Next Connection request Id. This value is shifted left when setting Request Id.
         * The least significant bit is used to indicate client (0) vs server (1).
         */
        std::atomic<uint64_t> next_request_id_;

        std::map<RequestKey, std::shared_ptr<Request>> requests QUICR_GUARDED_BY(state_mutex_);

        /**
         * Data is received with a track alias that is set by the publisher. The map key
         * track alias is the received publisher track alias specific to the connection. Data received
         * is matched to this track alias to find the subscriber handler that matches. The
         * subscribe handler has both received track alias and generated track alias.
         */
        std::map<std::pair<std::uint64_t, std::uint64_t>, std::shared_ptr<SubscribeTrackHandler>>
          sub_by_recv_track_alias;

        mutable std::mutex state_mutex_;

        const bool client_mode_;

        const std::shared_ptr<Logger> logger_;

        bool stop_{ false };

        const ServerConfig server_config_;

        const ClientConfig client_config_;

        std::atomic<Status> status_{ Status::kConnecting };

        const std::shared_ptr<Clock> clock_;

        const std::shared_ptr<Transport> quic_transport_; // **MUST** be last for proper order of destruction

        friend class PublishTrackHandler;
        friend class PublishFetchHandler;
        friend class SubscribeTrackHandler;
        friend class SessionManager;
    };

    struct [[deprecated("Use Session::Callbacks")]] Session::ClientCallbacks : public Session::Callbacks
    {
        virtual ~ClientCallbacks() = default;
    };

    struct [[deprecated("Use Session::Callbacks")]] Session::ServerCallbacks : public Session::Callbacks
    {
        virtual ~ServerCallbacks() = default;
    };

} // namespace quicr
