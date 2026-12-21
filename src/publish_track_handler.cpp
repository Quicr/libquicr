// SPDX-FileCopyrightText: Copyright (c) 2024 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#include "quicr/handlers/publish_track_handler.h"

#include "quicr/messages/message_serialisation.h"
#include "quicr/messages/parameters.h"
#include "quicr/session.h"
#include "request.h"
#include "stream.h"

#include <utility>

namespace quicr {
    PublishTrackHandler::PublishTrackHandler(const FullTrackName& full_track_name,
                                             TrackMode track_mode,
                                             uint8_t publisher_priority,
                                             uint8_t publish_object_priority,
                                             uint32_t default_ttl,
                                             std::optional<messages::StreamHeaderProperties> stream_mode,
                                             messages::Location largest_location)
      : TrackHandler(full_track_name)
      , default_track_mode_(track_mode)
      , publisher_priority_(publisher_priority)
      , publish_object_priority_(publish_object_priority)
      , default_ttl_(default_ttl)
      , largest_location_(largest_location)
    {
        switch (track_mode) {
            case TrackMode::kDatagram:
                if (stream_mode.has_value()) {
                    throw std::invalid_argument("Datagram track mode should not specify a stream mode");
                }
                break;
            case TrackMode::kStream:
                if (stream_mode.has_value()) {
                    stream_mode_.emplace(*stream_mode);
                } else {
                    stream_mode_.emplace(true, messages::SubgroupIdType::kExplicit, false, false, true);
                }
                break;
        }
    }

    void PublishTrackHandler::StatusChanged(Status) {}

    std::optional<PublishTrackHandler::Status> PublishTrackHandler::UpdateStatus(Status status) noexcept
    {
        if (publish_status_.exchange(status, std::memory_order_acq_rel) == status) {
            return std::nullopt;
        }
        return status;
    }

    void PublishTrackHandler::MetricsSampled(const PublishTrackMetrics&) {}

    void PublishTrackHandler::SampleMetrics(const MetricsTimeStampUs sample_time)
    {
        PublishTrackMetrics sample;
        {
            // TODO: This probably shouldn't use binding but protection directly on the counters
            std::lock_guard lock(binding_operation_mutex_);
            {
                std::lock_guard _(tx_metrics_->mutex);
                auto& quic = publish_track_metrics_.quic;
                quic.tx_queue_expired = tx_metrics_->tx_queue_expired;
                quic.tx_queue_discards = tx_metrics_->tx_queue_discards;
                quic.tx_delayed_callback = tx_metrics_->tx_delayed_callback;
                quic.tx_queue_size = std::exchange(tx_metrics_->tx_queue_size, {});
                quic.tx_callback_ms = std::exchange(tx_metrics_->tx_callback_ms, {});
                quic.tx_object_duration_us = std::exchange(tx_metrics_->tx_object_duration_us, {});
            }

            publish_track_metrics_.last_sample_time = sample_time;
            sample = publish_track_metrics_;
        }

        MetricsSampled(sample);
    }

    PublishTrackHandler::PublishObjectStatus PublishTrackHandler::ForwardPublishedData(
      bool is_new_stream,
      uint64_t group_id,
      uint64_t subgroup_id,
      std::shared_ptr<const std::vector<uint8_t>> data)
    {
        std::lock_guard lock(binding_operation_mutex_);

        const auto status = GetStatus();
        if (status == Status::kUnsubscribed || status == Status::kDoneByFin || status == Status::kNoSubscribers) {
            publish_track_metrics_.objects_dropped_not_ok++;
            return PublishObjectStatus::kNoSubscribers;
        }

        auto session = GetSession().lock();
        if (!session) {
            return PublishObjectStatus::kInternalError;
        }

        switch (status) {
            case Status::kOk:
                break;

            case Status::kPaused:
                publish_track_metrics_.objects_dropped_not_ok++;
                return PublishObjectStatus::kPaused;

            case Status::kPendingAnnounceResponse:
                [[fallthrough]];
            case Status::kNotAnnounced:
                [[fallthrough]];
            case Status::kNotConnected:
                publish_track_metrics_.objects_dropped_not_ok++;
                return PublishObjectStatus::kNotAnnounced;
            case Status::kAnnounceNotAuthorized:
                publish_track_metrics_.objects_dropped_not_ok++;
                return PublishObjectStatus::kNotAuthorized;
            case Status::kNewGroupRequested:
                [[fallthrough]];
            case Status::kSubscriptionUpdated: {
                // reset the status to ok to imply change
                if (!is_new_stream) {
                    break;
                }
                auto current = status;
                publish_status_.compare_exchange_strong(
                  current, Status::kOk, std::memory_order_acq_rel, std::memory_order_acquire);
                break;
            }
            case Status::kPendingPublishOk:
                publish_track_metrics_.objects_dropped_not_ok++;
                return PublishObjectStatus::kPendingPublishOk;
            default:
                publish_track_metrics_.objects_dropped_not_ok++;
                return PublishObjectStatus::kInternalError;
        }

        std::shared_ptr<Stream> stream;
        publish_track_metrics_.bytes_published += data->size();

        const auto& request = GetRequest();
        const auto request_stream = request ? request->GetStream() : nullptr;
        if (!request_stream) {
            return PublishTrackHandler::PublishObjectStatus::kNoSubscribers;
        }
        const auto connection = request_stream->GetConnection();

        Transport::EnqueueFlags eflags;

        if (group_id > largest_location_.group) {
            largest_location_.group = group_id;
            largest_location_.object = 0;
        }

        switch (default_track_mode_) {
            case TrackMode::kDatagram: {
                eflags.use_reliable = false;
                break;
            }
            default: {
                eflags.use_reliable = true;

                if (is_new_stream) {
                    // Do not pipeline on new stream till PublishObject() is called once
                    return PublishObjectStatus::kObjectDataIncomplete;
                }

                auto group_it = stream_info_by_group_.find(group_id);
                if (group_it == stream_info_by_group_.end()) {
                    return PublishTrackHandler::PublishObjectStatus::kInternalError;
                }
                auto subgroup_it = group_it->second.find(subgroup_id);
                if (subgroup_it == group_it->second.end()) {
                    return PublishTrackHandler::PublishObjectStatus::kInternalError;
                }

                stream = subgroup_it->second.stream;
                break;
            }
        }

        auto result = session->Enqueue(connection, stream, data, GetPublishObjectPriority(), default_ttl_, eflags);

        if (!result) {
            return PublishObjectStatus::kSubgroupClosed;
        }

        return PublishTrackHandler::PublishObjectStatus::kOk;
    }

    PublishTrackHandler::PublishObjectStatus PublishTrackHandler::PublishObject(
      const ObjectHeaders& object_headers,
      BytesSpan data,
      std::optional<messages::StreamHeaderProperties> stream_mode)
    {
        std::lock_guard lock(binding_operation_mutex_);

        const auto status = GetStatus();
        if (status == Status::kUnsubscribed || status == Status::kDoneByFin || status == Status::kNoSubscribers) {
            publish_track_metrics_.objects_dropped_not_ok++;
            return PublishObjectStatus::kNoSubscribers;
        }

        auto session = GetSession().lock();
        if (!session) {
            return PublishObjectStatus::kInternalError;
        }

        switch (status) {
            case Status::kOk:
                break;

            case Status::kPaused:
                publish_track_metrics_.objects_dropped_not_ok++;
                return PublishObjectStatus::kPaused;

            case Status::kPendingAnnounceResponse:
                [[fallthrough]];
            case Status::kNotAnnounced:
                [[fallthrough]];
            case Status::kNotConnected:
                publish_track_metrics_.objects_dropped_not_ok++;
                return PublishObjectStatus::kNotAnnounced;
            case Status::kAnnounceNotAuthorized:
                publish_track_metrics_.objects_dropped_not_ok++;
                return PublishObjectStatus::kNotAuthorized;
            case Status::kNewGroupRequested: {
                // reset the status to ok to imply change
                auto current = status;
                publish_status_.compare_exchange_strong(
                  current, Status::kOk, std::memory_order_acq_rel, std::memory_order_acquire);
                break;
            }
            case Status::kSubscriptionUpdated: {

                /*
                 * TODO: Need to revisit the below since subgroups doesn't really support this
                 * Always start a new stream on subscription update to support peering/pipelining
                 */

                auto current = status;
                publish_status_.compare_exchange_strong(
                  current, Status::kOk, std::memory_order_acq_rel, std::memory_order_acquire);
                break;
            }
            default:
                publish_track_metrics_.objects_dropped_not_ok++;
                return PublishObjectStatus::kInternalError;
        }

        const auto& request = GetRequest();
        const auto request_stream = request ? request->GetStream() : nullptr;
        if (!request_stream) {
            return PublishTrackHandler::PublishObjectStatus::kNoSubscribers;
        }
        const auto connection = request_stream->GetConnection();

        std::uint16_t ttl = object_headers.ttl.value_or(default_ttl_);
        const std::uint8_t priority = object_headers.priority.value_or(GetPublisherPriority());

        std::map<std::uint64_t, StreamInfo> subgroup_it;
        bool is_stream_header_needed{ false };
        uint64_t object_id_delta{ 0 };
        std::shared_ptr<Stream> stream;
        std::optional<messages::StreamHeaderProperties> subgroup_properties;

        if (default_track_mode_ == TrackMode::kStream) {
            // If this is the first time this group/subgroup has been seen, then a new stream is required
            auto group_it = stream_info_by_group_.find(object_headers.group_id);
            decltype(group_it->second.begin()) subgroup_it;

            if (group_it == stream_info_by_group_.end()) {
                auto [it, _] = stream_info_by_group_.try_emplace(object_headers.group_id);
                group_it = std::move(it);
            }

            subgroup_it = group_it->second.find(object_headers.subgroup_id);
            if (subgroup_it == group_it->second.end()) {
                const auto properties = stream_mode ? *stream_mode : GetStreamMode().value();
                if (properties.default_priority && object_headers.priority) {
                    throw std::invalid_argument("Cannot give an explicit priority to a subgroup that inherits one");
                }
                is_stream_header_needed = true;
                stream =
                  session->CreateStream(std::static_pointer_cast<PublishTrackHandler>(shared_from_this()), connection);
                publish_track_metrics_.opened_streams++;

                auto& subgroup_map = stream_info_by_group_[object_headers.group_id];
                const auto opened_priority = properties.default_priority ? std::nullopt : std::optional{ priority };
                auto [it, _] =
                  subgroup_map.emplace(object_headers.subgroup_id, StreamInfo{ stream, properties, opened_priority });
                subgroup_it = std::move(it);
            }

            const auto& properties = subgroup_it->second.properties;
            if (stream_mode && stream_mode->GetType() != properties.GetType()) {
                throw std::invalid_argument("Cannot change framing on an open subgroup stream");
            }
            if (object_headers.priority && object_headers.priority != subgroup_it->second.priority) {
                throw std::invalid_argument("Cannot change priority on an open subgroup stream");
            }
            subgroup_properties.emplace(properties);

            if (subgroup_it->second.last_object_id.has_value()) {
                object_id_delta = subgroup_it->second.last_object_id > object_headers.object_id
                                    ? object_headers.object_id
                                    : object_headers.object_id - *subgroup_it->second.last_object_id;
            } else {
                object_id_delta = object_headers.object_id + 1;
            }

            if (object_id_delta)
                object_id_delta--; // Adjust for delta in missing objects

            subgroup_it->second.last_object_id = object_headers.object_id;

            stream = subgroup_it->second.stream;
        }

        if (object_headers.group_id > largest_location_.group) {
            largest_location_.group = object_headers.group_id;
            largest_location_.object = object_headers.object_id;

        } else if (largest_location_.group == object_headers.group_id) {
            largest_location_.object = object_headers.object_id;
        }

        if (object_headers.track_mode.has_value() && object_headers.track_mode != default_track_mode_) {
            SetDefaultTrackMode(*object_headers.track_mode);
        }

        publish_track_metrics_.bytes_published += data.size();
        publish_track_metrics_.objects_published++;

        Transport::EnqueueFlags eflags;

        object_msg_buffer_.clear();

        switch (default_track_mode_) {
            case TrackMode::kDatagram: {
                messages::ObjectDatagram object;
                object.group_id = object_headers.group_id;
                object.object_id = object_headers.object_id;
                object.priority = priority;
                object.track_alias = GetTrackAlias().value();
                object.extensions = object_headers.extensions;
                object.immutable_extensions = object_headers.immutable_extensions;
                object.payload.assign(data.begin(), data.end());
                object_msg_buffer_ << object;
                break;
            }
            default: {
                // use stream per subgroup, group change
                eflags.use_reliable = true;

                const auto& properties = subgroup_properties.value();
                if (is_stream_header_needed) {
                    messages::StreamHeaderSubGroup subgroup_hdr;
                    subgroup_hdr.properties.emplace(properties);
                    subgroup_hdr.group_id = object_headers.group_id;
                    if (properties.subgroup_id_mode == messages::SubgroupIdType::kExplicit) {
                        subgroup_hdr.subgroup_id = object_headers.subgroup_id;
                    }

                    subgroup_hdr.publisher_priority = priority;
                    subgroup_hdr.track_alias = GetTrackAlias().value();
                    object_msg_buffer_ << subgroup_hdr;
                }

                messages::StreamSubGroupObject object;
                object.object_delta = object_id_delta;
                object.object_status = object_headers.status;
                object.properties.emplace(properties);
                object.extensions = object_headers.extensions;
                object.immutable_extensions = object_headers.immutable_extensions;
                object.payload.assign(data.begin(), data.end());
                object_msg_buffer_ << object;
                break;
            }
        }

        auto result =
          session->Enqueue(connection,
                           stream,
                           std::make_shared<std::vector<uint8_t>>(object_msg_buffer_.begin(), object_msg_buffer_.end()),
                           GetPublishObjectPriority(),
                           ttl,
                           eflags);

        if (!result) {
            return PublishObjectStatus::kSubgroupClosed;
        }

        return PublishTrackHandler::PublishObjectStatus::kOk;
    }

    void PublishTrackHandler::EndSubgroup(uint64_t group_id, uint64_t subgroup_id, bool completed)
    {
        std::lock_guard lock(binding_operation_mutex_);
        EndSubgroupInternal(group_id, subgroup_id, completed);
    }

    void PublishTrackHandler::EndSubgroupInternal(uint64_t group_id, uint64_t subgroup_id, bool completed)
    {
        auto session = GetSession().lock();

        if (!session) {
            return;
        }

        auto group_it = stream_info_by_group_.find(group_id);
        if (group_it == stream_info_by_group_.end()) {
            return;
        }

        auto subgroup_it = group_it->second.find(subgroup_id);
        if (subgroup_it == group_it->second.end()) {
            return;
        }

        object_msg_buffer_.clear();

        if (completed) {
            Transport::EnqueueFlags eflags;
            eflags.use_reliable = true;
            eflags.close_stream = true;

            const auto& request = GetRequest();
            const auto request_stream = request ? request->GetStream() : nullptr;
            const auto connection = request_stream ? request_stream->GetConnection() : nullptr;
            session->Enqueue(
              connection, subgroup_it->second.stream, {}, GetPublishObjectPriority(), default_ttl_, eflags);
        } else {
            session->ResetSubgroup(subgroup_it->second.stream);
        }

        group_it->second.erase(subgroup_it);
        if (group_it->second.empty()) {
            stream_info_by_group_.erase(group_it);
        }
    }

    void PublishTrackHandler::EndAllSubgroups(bool completed)
    {
        std::lock_guard lock(binding_operation_mutex_);
        EndAllSubgroupsInternal(completed);
    }

    void PublishTrackHandler::EndAllSubgroupsInternal(bool completed)
    {
        // EndSubgroup erases as it goes, so gather first rather than iterating the map it mutates.
        std::vector<std::pair<std::uint64_t, std::uint64_t>> open;
        for (const auto& [group_id, subgroups] : stream_info_by_group_) {
            for (const auto& [subgroup_id, _] : subgroups) {
                open.emplace_back(group_id, subgroup_id);
            }
        }

        for (const auto& [group_id, subgroup_id] : open) {
            EndSubgroupInternal(group_id, subgroup_id, completed);
        }
    }

    void PublishTrackHandler::RequestOkReceived(const messages::Parameters& params)
    {
        if (GetStatus() == Status::kPendingPublishOk) {
            // PUBLISH_OK.
            messages::ValidateParameters(params,
                                         { messages::ParameterType::kDeliveryTimeout,
                                           messages::ParameterType::kSubgroupDeliveryTimeout,
                                           messages::ParameterType::kSubscriberPriority,
                                           messages::ParameterType::kGroupOrder,
                                           messages::ParameterType::kSubscriptionFilter,
                                           messages::ParameterType::kNewGroupRequest,
                                           messages::ParameterType::kExpires,
                                           messages::ParameterType::kForward });
            // TODO: OBJECT_DELIVERY_TIMEOUT
            // TODO: SUBGROUP_DELIVERY_TIMEOUT
            // TODO: SUBSCRIBER_PRIORITY
            // TODO: GROUP_ORDER
            // TODO: SUBSCRIPTION_FILTER
            // TODO: EXPIRES

            const auto ngr = params.Get<std::uint64_t>(messages::ParameterType::kNewGroupRequest);
            if (ngr.has_value()) {
                if (!support_new_group_request_) {
                    throw messages::ProtocolViolationException("Must not request new group on non-dynamic track");
                }
                // TODO: Use the NEW_GROUP_REQUEST value to do something.
                SetStatus(Status::kNewGroupRequested);
            }

            const auto forward = messages::ResolveForward(params, true);
            SetStatus(forward ? Status::kOk : Status::kPaused);
        } else {
            // REQUEST_UPDATE_OK.
            // TODO: In theory largest_object here?
            // TODO: Handle unsolicited REQUEST_UPDATE_OK?
            // TODO: Add when stable - messages::ValidateParameters(params, { messages::ParameterType::kExpires });
            // TODO: EXPIRES.
        }
    }

    Reply<messages::Parameters, ErrorCode> PublishTrackHandler::RequestUpdateReceived(
      const messages::Parameters& params)
    {
        // The subscriber can update their subscription with lots of details.
        // TODO: AUTHORIZATION_TOKEN
        // TODO: OBJECT_DELIVERY_TIMEOUT
        // TODO: SUBGROUP_DELIVERY_TIMEOUT
        // TODO: SUBSCRIBER_PRIORITY
        // TODO: SUBSCRIPTION_FILTER
        if (params.Contains(messages::ParameterType::kForward)) {
            SetStatus(messages::ResolveForward(params, true) ? Status::kOk : Status::kPaused);
        }

        if (auto ngr = params.Get<std::uint64_t>(messages::ParameterType::kNewGroupRequest); ngr) {
            SetStatus(Status::kNewGroupRequested);
        }

        return messages::Parameters{};
    }

    void PublishTrackHandler::SubgroupCancelled(std::uint64_t, std::uint64_t) {}

    void PublishTrackHandler::StreamStopped(const std::shared_ptr<Stream>& stream)
    {
        std::optional<std::pair<std::uint64_t, std::uint64_t>> cancelled;
        {
            // Translate stream ID to group and subgroup IDs.
            std::lock_guard _(binding_operation_mutex_);
            for (const auto& [group_id, subgroups] : stream_info_by_group_) {
                for (const auto& [subgroup_id, stream_info] : subgroups) {
                    if (stream_info.stream == stream) {
                        cancelled.emplace(group_id, subgroup_id);
                    }
                }
            }
        }
        if (cancelled.has_value()) {
            SubgroupCancelled(cancelled->first, cancelled->second);
        }
    }
} // namespace quicr
