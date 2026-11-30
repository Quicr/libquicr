// SPDX-FileCopyrightText: Copyright (c) 2024 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

#include "quicr/errors.h"
#include "quicr/reply.h"
#include "quicr/session.h"
#include "quicr/utilities/expected.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace quicr {

    class SubscribeNamespaceHandler;

    /**
     * @brief Why a request was rejected, carried by the error of a `Reply`.
     *
     * @details Acceptance is expressed by the reply holding a value, so these are reasons for rejection
     *      only.
     */
    enum class RequestErrorCode : uint8_t
    {
        kInternalError = 1,       ///< Unspecified application or endpoint failure.
        kUnauthorized,            ///< Requester is not authorized.
        kTimeout,                 ///< Request could not be completed before its deadline.
        kNotSupported,            ///< Requested operation is unsupported.
        kMalformedAuthToken,      ///< Authorization token is malformed.
        kExpiredAuthToken,        ///< Authorization token has expired.
        kDoesNotExist,            ///< Requested resource does not exist.
        kInvalidRange,            ///< Requested object range is invalid.
        kMalformedTrack,          ///< Track name or properties are malformed.
        kDuplicateSubscription,   ///< Equivalent subscription already exists.
        kUninterested,            ///< Endpoint is no longer interested.
        kPrefixOverlap,           ///< Namespace prefix overlaps an existing request incompatibly.
        kInvalidJoiningRequestId, ///< Joining fetch references an invalid request.
        kRedirect,                ///< A request should redirect with the given Redirect info.
        kGoingAway,               ///< The request is going away.
    };

    /**
     * @brief Why a publish was rejected, carried by the error of a `Reply`.
     *
     * @details Acceptance is expressed by the reply holding a `PublishResponse`, so these are reasons for
     *      rejection only.
     */
    enum class PublishErrorCode : std::uint8_t
    {
        kInternalError = 1, ///< Unspecified application or endpoint failure.
        kNotSupported,      ///< Receiving publications is unsupported.
        kNotAuthorized,     ///< Publisher is not authorized.
        kRejected,          ///< Publication was declined for another reason.
    };

    /// @brief Successful application response to an inbound PUBLISH request.
    struct PublishResponse
    {
        const PublishOkAttributes attributes; ///< Attributes to return in PUBLISH_OK.

        std::shared_ptr<SubscribeTrackHandler>
          handler; ///< Handler that receives objects from the accepted publication.
    };

    /**
     * @brief Why a publish namespace was rejected, carried by the error of a `Reply`.
     *
     * @details Acceptance is expressed by the reply holding a value, so `kOk` is vestigial and should not
     *      be returned as an error.
     */
    enum class PublishNamespaceErrorCode : uint8_t
    {
        kOk = 0,        ///< Vestigial success value; do not return it as an error.
        kInternalError, ///< Unspecified application or endpoint failure.
        kRedirect       ///< Retry the namespace publication using the supplied redirect.
    };

    /**
     * @brief Why a fetch was rejected, carried by the error of a `Reply`.
     *
     * @details Acceptance is expressed by the reply holding a `FetchResponse`, so `kOk` is vestigial and
     *      should not be returned as an error.
     */
    enum class FetchErrorCode : uint8_t
    {
        kOk = 0,        ///< Vestigial success value; do not return it as an error.
        kInvalidRange,  ///< Requested fetch range is invalid.
        kNoObjects,     ///< No objects are available in the requested range.
        kInternalError, ///< Unspecified application or endpoint failure.
        kRedirect,      ///< The fetch should be retried using the supplied redirect.
        // TODO: Expand reasons.
    };

    /**
     * @brief Callback interface for session events common to both client and server mode
     *
     * @details Callbacks that answer an inbound request return a `Reply`, which carries either the response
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
    struct Session::Callbacks
    {
        /// @brief Destroy the callback interface.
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
         * @details Return the publish response to accept. Defaults to rejecting with `kNotSupported`.
         *
         * @param request_id Incoming publish request ID
         * @param session Session that received the request.
         * @param publish_attributes Attributes of the publish
         * @param sub_ns_handler Matching subscribe namespace handler, if any
         * @return Immediate or deferred acceptance response, or rejection reason.
         */
        virtual Reply<const PublishResponse, PublishErrorCode> PublishReceived(
          const std::shared_ptr<Session>& session,
          std::uint64_t request_id,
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
         * @param request_id Request ID received.
         * @param session Session that received the request.
         * @param track_full_name Track full name
         * @param attributes Fetch attributes received.
         * @return Immediate or deferred fetch response, or rejection reason.
         */
        virtual Reply<const FetchResponse, FetchErrorCode> StandaloneFetchReceived(
          const std::shared_ptr<Session>& session,
          std::uint64_t request_id,
          const FullTrackName& track_full_name,
          const StandaloneFetchAttributes& attributes);

        /**
         * @brief Event to run on receiving a Joining Fetch request.
         *
         * @details Defaults to rejecting with `kInternalError`, since fetch is not served unless implemented.
         *
         * @param request_id Request ID received.
         * @param session Session that received the request.
         * @param track_full_name Track full name
         * @param attributes Fetch attributes received.
         * @return Immediate or deferred fetch response, or rejection reason.
         */
        virtual Reply<const FetchResponse, FetchErrorCode> JoiningFetchReceived(
          const std::shared_ptr<Session>& session,
          std::uint64_t request_id,
          const FullTrackName& track_full_name,
          const JoiningFetchAttributes& attributes);

        /**
         * @brief Callback notification that the peer cancelled a FETCH
         *
         * @param request_id Request ID of the cancelled FETCH.
         * @param session Session that received the cancellation.
         */
        virtual void FetchCancelReceived(const std::shared_ptr<Session>& session, std::uint64_t request_id);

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
    };

    /**
     * @brief Callback interface for session events specific to client mode
     */
    struct Session::ClientCallbacks : public Session::Callbacks
    {
        /// @brief Destroy the client callback interface.
        virtual ~ClientCallbacks() = default;

        /**
         * @brief Callback notification for new subscribe received that doesn't match an existing publish track
         *
         * @details Client mode only. When a new subscribe is received that doesn't match any existing publish
         *      track, this method signals the application that there is a new subscribe full track name. To
         *      serve it, `BindPublisherTrack()` within this callback, or before completing a deferred reply.
         *      That attaches a publish handler to this subscribe. `PublishTrack()` is a separate publisher-
         *      initiated request and does not answer this subscribe. A successful reply is answered with
         *      SUBSCRIBE_OK when a publish track is registered. Returning an error sends REQUEST_ERROR with
         *      that reason. A successful reply that did not register a track is rejected as not existing.
         *
         *      Defaults to accepting without publishing a track, which the session then rejects as not existing.
         *
         * @param request_id Request ID of the inbound subscribe
         * @param track_full_name Track full name
         * @param session Session that received the request.
         * @param subscribe_attributes Subscribe attributes received
         * @return Immediate or deferred acceptance, or rejection reason.
         */
        virtual Reply<void, ErrorCode> UnpublishedSubscribeReceived(const std::shared_ptr<Session>& session,
                                                                    std::uint64_t request_id,
                                                                    const FullTrackName& track_full_name,
                                                                    const SubscribeAttributes& subscribe_attributes);
    };

    /**
     * @brief Callback interface for session events specific to server mode
     */
    struct Session::ServerCallbacks : public Session::Callbacks
    {
        /// @brief Destroy the server callback interface.
        virtual ~ServerCallbacks() = default;

        /**
         * @brief Notify that a server-side QUIC stream closed.
         * @param stream_id Identifier of the closed stream.
         * @param flag Event that closed the stream direction.
         */
        virtual void OnStreamClosed(std::uint64_t stream_id, StreamClosedFlag flag);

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
        virtual Reply<void, RequestErrorCode> SubscribeTracksReceived(const std::shared_ptr<Session>& session,
                                                                      const TrackNamespace& prefix_namespace,
                                                                      const SubscribeNamespaceAttributes& attributes);

        /**
         * @brief Callback notification for new subscribe received
         *
         * @details Server mode only. Defaults to accepting with an empty `SubscribeResponse`.
         *
         * @param request_id Request ID received
         * @param session Session that received the request.
         * @param track_full_name Track full name
         * @param subscribe_attributes Subscribe attributes received
         * @return Immediate or deferred subscribe response, or rejection reason.
         */
        virtual Reply<SubscribeResponse, RequestErrorCode> SubscribeReceived(
          const std::shared_ptr<Session>& session,
          std::uint64_t request_id,
          const FullTrackName& track_full_name,
          const SubscribeAttributes& subscribe_attributes);

        /**
         * @brief New group requested received by a subscription
         *
         * @details Server mode only.
         *
         * @param track_full_name Track full name
         * @param group_id Group ID requested — should be plus one of current group or zero
         * @return Immediate or deferred acknowledgment, or rejection reason.
         */
        virtual Reply<void, ErrorCode> NewGroupRequested(const FullTrackName& track_full_name, std::uint64_t group_id);

        /**
         * @brief Callback notification for publish namespace done received
         *
         * @details Server mode only. The callback will indicate that publish namespace done has been received.
         *      The app is responsible for forwarding a copy of the publish namespace done message to the
         *      subscribe namespace connections whose prefix matches.
         *
         * @param request_id Request ID for the namespace that is done
         * @param session Session that received the notification.
         */
        virtual void PublishNamespaceDoneReceived(const std::shared_ptr<Session>& session, std::uint64_t request_id);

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
         * @param request_id Request ID received
         * @param session Session that received the request.
         */
        virtual void UnsubscribeReceived(const std::shared_ptr<Session>& session, std::uint64_t request_id);

        /**
         * @brief Callback notification on publish done received
         *
         * @details Server mode only.
         *
         * @param request_id Request ID received
         * @param session Session that received the notification.
         */
        virtual void PublishDoneReceived(const std::shared_ptr<Session>& session, std::uint64_t request_id);
    };
}
