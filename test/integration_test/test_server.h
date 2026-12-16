// SPDX-FileCopyrightText: Copyright (c) 2025 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

#include "quicr/handlers/publish_track_handler.h"
#include "quicr/handlers/subscribe_track_handler.h"
#include "quicr/log.h"
#include "quicr/session.h"
#include "stream.h"

#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <unordered_map>
#include <vector>

namespace quicr_test {
    class TestServer;

    /**
     * @brief Subscribe track handler for receiving objects from publishers
     */
    class TestSubscribeTrackHandler : public quicr::SubscribeTrackHandler
    {
      public:
        TestSubscribeTrackHandler(const quicr::FullTrackName& full_track_name, bool is_publisher_initiated = false)
          : SubscribeTrackHandler(full_track_name,
                                  3,
                                  quicr::messages::GroupOrder::kAscending,
                                  std::monostate{},
                                  std::nullopt,
                                  is_publisher_initiated)
        {
        }

        void SetPublishHandler(std::shared_ptr<quicr::PublishTrackHandler> pub_handler)
        {
            std::lock_guard lock(mutex_);
            pub_handler_ = pub_handler;
        }

        using quicr::TrackHandler::GetSession;

        void ObjectReceived(const quicr::ObjectHeaders& object_headers,
                            quicr::BytesSpan data,
                            std::optional<quicr::messages::StreamHeaderProperties> stream_mode = std::nullopt) override
        {
            std::lock_guard lock(mutex_);
            // Forward to subscriber if we have a publish handler bound
            if (pub_handler_) {
                // The received priority is the origin publisher priority. Sending uses the
                // subscriber priority already stored as the publish object priority.
                if (object_headers.priority.has_value()) {
                    pub_handler_->SetPublisherPriority(*object_headers.priority);
                }
                pub_handler_->PublishObject(object_headers, data, stream_mode);
            }
        }

        void ObjectStatusReceived(std::uint64_t group_id,
                                  std::uint64_t object_id,
                                  std::uint8_t priority,
                                  quicr::ObjectStatus status,
                                  std::optional<quicr::Extensions> extensions,
                                  std::optional<quicr::Extensions> immutable_extensions) override
        {
            std::lock_guard lock(mutex_);
            if (pub_handler_) {
                pub_handler_->PublishObject(
                  quicr::ObjectHeaders{
                    .group_id = group_id,
                    .object_id = object_id,
                    .payload_length = 0,
                    .status = status,
                    .priority = priority,
                    .ttl = std::nullopt,
                    .track_mode = std::nullopt,
                    .extensions = std::move(extensions),
                    .immutable_extensions = std::move(immutable_extensions),
                  },
                  {});
            }
        }

        void StatusChanged([[maybe_unused]] Status status) override {}

        void SubgroupEnded(std::uint64_t group_id, std::uint64_t subgroup_id, [[maybe_unused]] bool reset) override
        {
            std::lock_guard lock(mutex_);
            if (pub_handler_) {
                pub_handler_->EndSubgroup(group_id, subgroup_id);
            }
        }

      private:
        mutable std::mutex mutex_;
        std::shared_ptr<quicr::PublishTrackHandler> pub_handler_;
    };

    /**
     * @brief Publish track handler for sending objects to subscribers
     */
    class TestPublishTrackHandler : public quicr::PublishTrackHandler
    {
      public:
        TestPublishTrackHandler(const quicr::FullTrackName& full_track_name,
                                quicr::TrackMode track_mode,
                                uint8_t publisher_priority,
                                uint8_t publish_object_priority,
                                uint32_t default_ttl,
                                const std::weak_ptr<TestServer> server = {})
          : quicr::PublishTrackHandler(full_track_name,
                                       track_mode,
                                       publisher_priority,
                                       publish_object_priority,
                                       default_ttl)
          , server_(server)
        {
        }

        void StatusChanged(Status status) override;

        using quicr::TrackHandler::GetSession;

        /// @returns The stream the subgroup is being written to, or nullptr.
        std::shared_ptr<quicr::Stream> GetSubgroupStream(std::uint64_t group_id, std::uint64_t subgroup_id) const
        {
            const auto group_it = stream_info_by_group_.find(group_id);
            if (group_it == stream_info_by_group_.end()) {
                return nullptr;
            }
            const auto subgroup_it = group_it->second.find(subgroup_id);
            if (subgroup_it == group_it->second.end()) {
                return nullptr;
            }
            return subgroup_it->second.stream;
        }

        void SubgroupCancelled(std::uint64_t group_id, std::uint64_t subgroup_id) override
        {
            std::lock_guard lock(cancelled_mutex_);
            cancelled_.emplace_back(group_id, subgroup_id);
        }

        /// @returns Every subgroup the subscriber has cancelled, in order.
        std::vector<std::pair<std::uint64_t, std::uint64_t>> GetCancelledSubgroups() const
        {
            std::lock_guard lock(cancelled_mutex_);
            return cancelled_;
        }

      private:
        std::weak_ptr<TestServer> server_;
        mutable std::mutex cancelled_mutex_;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> cancelled_;
    };

    class TestServer final
      : public quicr::Session::Callbacks
      , public std::enable_shared_from_this<TestServer>
    {
      public:
        static std::shared_ptr<TestServer> Create() { return std::make_shared<TestServer>(); }

        void SetSetupReceivedPromise(std::promise<quicr::SetupAttributes> promise)
        {
            std::lock_guard lock(state_mutex_);
            setup_received_ = std::move(promise);
        }

        void SetSessionEstablishedPromise(std::promise<std::shared_ptr<quicr::Session>> promise)
        {
            std::lock_guard lock(state_mutex_);
            session_established_ = std::move(promise);
        }

        quicr::Expected<void, quicr::Error<quicr::ErrorCode>> SetupReceived(
          const std::shared_ptr<quicr::Session>& session,
          const quicr::SetupAttributes& setup_attributes) override;

        struct AvailableTrack
        {
            quicr::FullTrackName full_track_name;
            quicr::messages::Location start_location;
            quicr::PublishAttributes attributes;
        };

        struct SubscribeDetails
        {
            uint64_t request_id;
            quicr::FullTrackName track_full_name;
            quicr::SubscribeAttributes subscribe_attributes;
        };

        struct SubscribeNamespaceDetails
        {
            quicr::TrackNamespace prefix_namespace;
            quicr::SubscribeNamespaceAttributes attributes;
        };

        struct PublishNamespaceDetails
        {
            quicr::TrackNamespace track_namespace;
            quicr::PublishNamespaceAttributes attributes;
        };

        struct UnsubscribeReceivedDetails
        {
            enum class HandlerType
            {
                kSubscribeTrack,
                kPublishTrack,
            };

            uint64_t request_id;
            HandlerType handler_type;
        };

        // Data to respond with when a fetch is received
        struct FetchResponseData
        {
            quicr::ObjectHeaders headers{};
            std::vector<uint8_t> payload;
        };

        struct JoiningFetchDetails
        {
            std::uint64_t connection_id;
            std::uint64_t request_id;
            quicr::FullTrackName track_full_name;
            quicr::JoiningFetchAttributes attributes;
        };

        struct ConnectionMetricsDetails
        {
            /// The session the sample came from, so a relay can key metrics per connection.
            std::shared_ptr<quicr::Session> session;
            quicr::ConnectionMetrics metrics;
        };

        void SetConnectionMetricsPromise(std::promise<ConnectionMetricsDetails> promise)
        {
            std::lock_guard lock(state_mutex_);
            connection_metrics_promise_ = std::move(promise);
        }

        /// @returns Number of distinct sessions that have reported connection metrics.
        std::size_t GetMetricsReportingSessionCount() const
        {
            std::lock_guard lock(state_mutex_);
            return metrics_reporting_sessions_.size();
        }

        // Set up promise for subscription event
        void SetSubscribePromise(std::promise<SubscribeDetails> promise) { subscribe_promise_ = std::move(promise); }

        void SetSubscribeError(quicr::RequestErrorCode reason_code,
                               std::string error_reason,
                               std::optional<quicr::Redirect> redirect = std::nullopt)
        {
            std::lock_guard lock(state_mutex_);
            subscribe_error_ =
              quicr::Error<quicr::RequestErrorCode>{ reason_code, std::move(error_reason), std::move(redirect) };
        }

        void SetPublishError(quicr::PublishErrorCode reason_code, std::string error_reason)
        {
            std::lock_guard lock(state_mutex_);
            publish_error_ = quicr::Error<quicr::PublishErrorCode>{ reason_code, std::move(error_reason) };
        }

        void SetPublishAuthTokensPromise(std::promise<std::vector<quicr::messages::AuthToken>> promise)
        {
            std::lock_guard lock(state_mutex_);
            publish_auth_tokens_promise_ = std::move(promise);
        }

        void SetTrackStatusError(std::optional<quicr::Error<quicr::RequestErrorCode>> error)
        {
            std::lock_guard _(state_mutex_);
            track_status_error_ = std::move(error);
        }

        void SetTrackStatusResponse(quicr::TrackStatusResponse response) { track_status_state_ = std::move(response); }

        void DeferTrackStatusReply()
        {
            std::lock_guard lock(state_mutex_);
            defer_track_status_reply_ = true;
        }

        bool HasDeferredTrackStatusReply() const
        {
            std::lock_guard lock(state_mutex_);
            return static_cast<bool>(track_status_completion_);
        }

        void AcceptDeferredTrackStatus();

        // Set up promise for subscribe namespace event
        void SetSubscribeNamespacePromise(std::promise<SubscribeNamespaceDetails> promise)
        {
            subscribe_namespace_promise_ = std::move(promise);
        }

        void DeferSubscribeNamespaceReply()
        {
            std::lock_guard lock(state_mutex_);
            defer_subscribe_namespace_reply_ = true;
        }

        bool HasDeferredSubscribeNamespaceReply() const
        {
            std::lock_guard lock(state_mutex_);
            return static_cast<bool>(subscribe_namespace_completion_);
        }

        void RejectDeferredSubscribeNamespace(quicr::RequestErrorCode code, std::string reason);

        void SetUnsubscribeNamespacePromise(std::promise<quicr::TrackNamespace> promise)
        {
            std::lock_guard lock(state_mutex_);
            unsubscribe_namespace_promise_ = std::move(promise);
        }

        void SetPublishAcceptedPromise(std::promise<quicr::FullTrackName> promise)
        {
            publish_accepted_promise_ = std::move(promise);
        }

        // Set up promise for publish namespace event
        void SetPublishNamespacePromise(std::promise<PublishNamespaceDetails> promise)
        {
            publish_namespace_promise_ = std::move(promise);
        }

        // Unsubscribe received via PublishTrackHandler::StatusChanged.
        void SetUnsubscribePromise(std::promise<void> promise) { unsubscribe_promise_ = std::move(promise); }

        // UnsubscribeReceived(const std::shared_ptr<quicr::Session>& session,) server callback from
        // OnRemoteRequestClose().
        void SetUnsubscribeReceivedPromise(std::promise<UnsubscribeReceivedDetails> promise)
        {
            unsubscribe_received_promise_ = std::move(promise);
        }

        void SetExpectedUnsubscribeHandlerType(UnsubscribeReceivedDetails::HandlerType handler_type)
        {
            expected_unsubscribe_handler_type_ = handler_type;
        }

        // PublishNamespaceDone received.
        void SetPublishNamespaceDonePromise(std::promise<uint64_t> promise)
        {
            publish_namespace_done_promise_ = std::move(promise);
        }

        /// @returns The publish track handler the server bound for a subscriber, or nullptr.
        std::shared_ptr<TestPublishTrackHandler> GetSubscriberPublishHandler(std::uint64_t track_alias) const;

        /// @returns The subscribe track handler the server made for a client's PUBLISH, or nullptr.
        std::shared_ptr<TestSubscribeTrackHandler> GetPublisherSubscribeHandler(std::uint64_t track_alias) const;

        void MockStreamClosed(std::uint64_t track_alias,
                              const std::shared_ptr<quicr::Stream>& stream,
                              quicr::StreamClosedFlag flag)
        {
            std::shared_ptr<quicr::Session> session;
            {
                std::lock_guard lock(state_mutex_);
                if (const auto it = subscribe_sessions_.find(track_alias); it != subscribe_sessions_.end()) {
                    session = it->second.lock();
                }
            }
            if (session != nullptr) {
                session->GetDefaultConnection()->OnStreamClosed(stream, flag);
            }
        }
        /**
         * @brief Unbind the publish track handler the server bound for a subscriber
         *
         * @details Drives Session::UnbindPublisherTrack, the server-side teardown path, which has no
         *      other caller in this repository.
         *
         * @param track_alias           Track alias of the subscription
         * @param send_publish_done     True to send PUBLISH_DONE to the subscriber
         *
         * @returns True if a bound handler was found and unbound
         */
        bool UnbindSubscriberPublishTrack(std::uint64_t track_alias, bool send_publish_done = false);

        /**
         * Check the state of a stream.
         * @param stream_id The stream to query.
         * @return Stream closure, or std::nullopt if not closed.
         */
        std::optional<std::set<quicr::StreamClosedFlag>> CheckStreamState(std::uint64_t stream_id) const
        {
            std::lock_guard lock(state_mutex_);
            const auto it = closed_streams_.find(stream_id);
            if (it == closed_streams_.end()) {
                return std::nullopt;
            }
            return it->second;
        }

        // True = reset, false = FIN, nullopt = not closed.
        std::vector<std::uint64_t> GetClosedStreamIds() const
        {
            std::lock_guard lock(state_mutex_);
            std::vector<std::uint64_t> stream_ids;
            for (const auto& [stream_id, flags] : closed_streams_) {
                stream_ids.push_back(stream_id);
            }
            return stream_ids;
        }

        std::optional<bool> WasStreamReset(std::uint64_t stream_id) const
        {
            std::lock_guard lock(state_mutex_);
            const auto it = closed_streams_.find(stream_id);
            if (it == closed_streams_.end()) {
                return std::nullopt;
            }
            if (it->second.contains(quicr::StreamClosedFlag::kReset)) {
                return true;
            }
            if (it->second.contains(quicr::StreamClosedFlag::kFin)) {
                return false;
            }
            return std::nullopt;
        }

        // Set up data to respond with when a fetch is received
        void SetFetchResponseData(std::vector<FetchResponseData> data) { fetch_response_data_ = std::move(data); }

        void SetJoiningFetchPromise(std::promise<JoiningFetchDetails> promise)
        {
            joining_fetch_promise_ = std::move(promise);
        }

        void AddKnownPublishedNamespace(const quicr::TrackNamespace& track_namespace);
        void AddKnownPublishedTrack(const quicr::FullTrackName& track,

                                    const std::optional<quicr::messages::Location>& largest_location,
                                    const quicr::PublishAttributes& attributes);

      protected:
        void OnStreamClosed(std::uint64_t stream_id, quicr::StreamClosedFlag flag) override
        {
            std::lock_guard lock(state_mutex_);
            closed_streams_[stream_id].insert(flag);
        }

        void MetricsSampled(const std::shared_ptr<quicr::Session>& session,
                            const quicr::ConnectionMetrics& metrics) override
        {
            std::lock_guard lock(state_mutex_);
            metrics_reporting_sessions_.insert(session.get());
            if (connection_metrics_promise_.has_value()) {
                connection_metrics_promise_->set_value({ session, metrics });
                connection_metrics_promise_.reset();
            }
        }

        void PublishNamespaceDoneReceived(const std::shared_ptr<quicr::Session>& session,
                                          const quicr::RequestInfo& request) override
        {
            std::lock_guard lock(state_mutex_);
            if (publish_namespace_done_promise_.has_value()) {
                publish_namespace_done_promise_->set_value(request.request_id);
                publish_namespace_done_promise_.reset();
            }
        }

        void UnsubscribeNamespaceReceived(const std::shared_ptr<quicr::Session>&,
                                          const quicr::TrackNamespace& prefix_namespace) override;

        void FetchCancelReceived(const std::shared_ptr<quicr::Session>&, const quicr::RequestInfo&) override {}

        quicr::Reply<const quicr::PublishResponse, quicr::PublishErrorCode> PublishReceived(
          const std::shared_ptr<quicr::Session>& session,
          const quicr::RequestInfo& request,
          const quicr::PublishAttributes& publish_attributes,
          std::weak_ptr<quicr::SubscribeNamespaceHandler> ns_handler) override;

        quicr::Reply<const quicr::FetchResponse, quicr::FetchErrorCode> StandaloneFetchReceived(
          const std::shared_ptr<quicr::Session>& session,
          const quicr::RequestInfo& request,
          const quicr::FullTrackName& track_full_name,
          const quicr::StandaloneFetchAttributes& attrs) override;

        quicr::Reply<const quicr::FetchResponse, quicr::FetchErrorCode> JoiningFetchReceived(
          const std::shared_ptr<quicr::Session>& session,
          const quicr::RequestInfo& request,
          const quicr::FullTrackName& track_full_name,
          const quicr::JoiningFetchAttributes& attrs) override;

        quicr::Reply<quicr::SubscribeResponse, quicr::RequestErrorCode> SubscribeReceived(
          const std::shared_ptr<quicr::Session>& session,
          const quicr::RequestInfo& request,
          const quicr::FullTrackName& track_full_name,
          const quicr::SubscribeAttributes& subscribe_attributes) override;

        quicr::Reply<quicr::TrackStatusResponse, quicr::RequestErrorCode> TrackStatusReceived(
          const std::shared_ptr<quicr::Session>& session,
          const quicr::FullTrackName& track_full_name) override;

        void PublishDoneReceived(const std::shared_ptr<quicr::Session>& session,
                                 const quicr::RequestInfo& request) override;

        quicr::Reply<void, quicr::RequestErrorCode> SubscribeTracksReceived(
          const std::shared_ptr<quicr::Session>& session,
          const quicr::TrackNamespace& prefix_namespace,
          const quicr::SubscribeNamespaceAttributes& attributes) override;

        quicr::Reply<std::vector<quicr::TrackNamespace>, quicr::RequestErrorCode> SubscribeNamespaceReceived(
          const std::shared_ptr<quicr::Session>& session,
          const quicr::TrackNamespace& prefix_namespace,
          const quicr::SubscribeNamespaceAttributes& attributes) override;

        quicr::Reply<void, quicr::PublishNamespaceErrorCode> PublishNamespaceReceived(
          const std::shared_ptr<quicr::Session>& session,
          const quicr::TrackNamespace& track_namespace,
          const quicr::PublishNamespaceAttributes& publish_announce_attributes) override;

        quicr::Reply<void, quicr::ErrorCode> NewGroupRequested(const quicr::FullTrackName& track_full_name,
                                                               std::uint64_t group_id) override;

        void UnsubscribeReceived(const std::shared_ptr<quicr::Session>& session,
                                 const quicr::RequestInfo& request) override;

      public:
        std::optional<std::promise<quicr::FullTrackName>> publish_accepted_promise_;
        std::optional<std::promise<void>> unsubscribe_promise_;

      private:
        mutable std::mutex state_mutex_;
        std::optional<std::promise<quicr::SetupAttributes>> setup_received_;
        std::optional<std::promise<std::shared_ptr<quicr::Session>>> session_established_;

        std::optional<std::promise<SubscribeDetails>> subscribe_promise_;
        std::optional<quicr::Error<quicr::RequestErrorCode>> subscribe_error_;
        std::optional<quicr::Error<quicr::PublishErrorCode>> publish_error_;
        std::optional<std::promise<std::vector<quicr::messages::AuthToken>>> publish_auth_tokens_promise_;
        std::optional<quicr::Error<quicr::RequestErrorCode>> track_status_error_;
        std::optional<quicr::TrackStatusResponse> track_status_state_;
        bool defer_track_status_reply_{ false };
        std::function<void()> track_status_completion_;
        std::optional<std::promise<SubscribeNamespaceDetails>> subscribe_namespace_promise_;
        bool defer_subscribe_namespace_reply_{ false };
        quicr::Reply<std::vector<quicr::TrackNamespace>, quicr::RequestErrorCode>::CompletionType
          subscribe_namespace_completion_;
        std::optional<std::promise<quicr::TrackNamespace>> unsubscribe_namespace_promise_;
        std::optional<std::promise<PublishNamespaceDetails>> publish_namespace_promise_;
        std::optional<std::promise<JoiningFetchDetails>> joining_fetch_promise_;
        std::optional<std::promise<uint64_t>> publish_namespace_done_promise_;
        std::optional<std::promise<ConnectionMetricsDetails>> connection_metrics_promise_;
        std::set<const quicr::Session*> metrics_reporting_sessions_;
        std::optional<std::promise<UnsubscribeReceivedDetails>> unsubscribe_received_promise_;
        std::optional<UnsubscribeReceivedDetails::HandlerType> expected_unsubscribe_handler_type_;
        std::map<std::uint64_t, std::set<quicr::StreamClosedFlag>> closed_streams_;
        std::vector<FetchResponseData> fetch_response_data_;

        std::vector<quicr::TrackNamespace> known_published_namespaces_;
        std::vector<AvailableTrack> known_published_tracks_;

        std::unordered_map<quicr::TrackNamespace, std::weak_ptr<quicr::Session>> namespace_subscribers_;

        // Subscriber publish handlers: [track_alias] -> PublishTrackHandler
        std::map<std::uint64_t, std::shared_ptr<TestPublishTrackHandler>> subscribes_;

        // Session that bound each subscriber publish handler: [track_alias] -> Session
        /// Weak so the callbacks, which the transport owns, do not keep the sessions (and through them the
        /// transport) alive in a cycle.
        std::map<std::uint64_t, std::weak_ptr<quicr::Session>> subscribe_sessions_;

        // Publisher subscribe handlers: [track_alias] -> SubscribeTrackHandler
        std::map<std::uint64_t, std::shared_ptr<TestSubscribeTrackHandler>> pub_subscribes_;
    };

}
