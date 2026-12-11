// SPDX-FileCopyrightText: Copyright (c) 2024 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#include "quicr/handlers/subscribe_track_handler.h"

#include "quicr/containers/stream_buffer.h"
#include "quicr/log.h"
#include "quicr/messages/message_serialisation.h"
#include "quicr/messages/parameters.h"
#include "quicr/session.h"
#include "request.h"

namespace quicr {

    void SubscribeTrackHandler::SupportNewGroupRequest(bool is_supported) noexcept
    {
        support_new_group_request_ = is_supported;
    }

    void SubscribeTrackHandler::ObjectReceived(
      [[maybe_unused]] const ObjectHeaders& object_headers,
      [[maybe_unused]] BytesSpan data,
      [[maybe_unused]] std::optional<messages::StreamHeaderProperties> stream_mode)
    {
    }

    void SubscribeTrackHandler::DgramDataRecv(std::shared_ptr<const std::vector<uint8_t>> data)
    {
        dgram_buffer_.Clear();
        dgram_buffer_.Push(*data);

        // Payload or status?
        const auto properties = messages::DatagramHeaderProperties(data->front());
        if (properties.status) {
            messages::ObjectDatagramStatus status_msg;
            if (dgram_buffer_ >> status_msg) {
                subscribe_track_metrics_.objects_received++;

                ObjectStatusReceived(status_msg.group_id,
                                     status_msg.object_id,
                                     status_msg.publisher_priority.value_or(
                                       subscriber_priority_), // TODO: This should be publisher priority.
                                     status_msg.status,
                                     std::move(status_msg.extensions),
                                     std::move(status_msg.immutable_extensions));
            }
            return;
        }

        // Data.
        messages::ObjectDatagram msg;
        if (dgram_buffer_ >> msg) {

            subscribe_track_metrics_.objects_received++;
            subscribe_track_metrics_.bytes_received += msg.payload.size();

            ObjectReceived(
              {
                msg.group_id,
                msg.object_id,
                0, // datagrams don't have subgroups
                msg.payload.size(),
                ObjectStatus::kAvailable,
                msg.priority,
                std::nullopt,
                TrackMode::kDatagram,
                std::move(msg.extensions),
                std::move(msg.immutable_extensions),
              },
              std::move(msg.payload));
        }
    }

    bool SubscribeTrackHandler::Pause()
    {
        std::lock_guard _(binding_operation_mutex_);

        auto session = GetSession().lock();
        if (!session) {
            throw std::runtime_error("Handlers must be registered to a session to perform track actions");
        }

        const auto& request = GetRequest();
        const auto request_stream = request ? request->GetStream() : nullptr;
        if (status_ == Status::kPaused || status_ == Status::kNotConnected || request_stream == nullptr) {
            return false;
        }

        status_ = Status::kPaused;
        session->SendRequestUpdate(
          request_stream, TrackHash(GetFullTrackName()), std::nullopt, GetSubscriberPriority(), false);

        return true;
    }

    bool SubscribeTrackHandler::Resume()
    {
        std::lock_guard _(binding_operation_mutex_);

        auto session = GetSession().lock();
        if (!session) {
            throw std::runtime_error("Handlers must be registered to a session to perform track actions");
        }

        const auto& request = GetRequest();
        const auto request_stream = request ? request->GetStream() : nullptr;
        if (request_stream == nullptr) {
            return false;
        }

        if (status_ != Status::kPaused) {
            return false;
        }

        status_ = Status::kOk;
        session->SendRequestUpdate(
          request_stream, TrackHash(GetFullTrackName()), std::nullopt, GetSubscriberPriority(), true);

        return true;
    }

    bool SubscribeTrackHandler::RequestNewGroup(uint64_t group_id)
    {
        std::lock_guard _(binding_operation_mutex_);

        auto session = GetSession().lock();
        if (!session) {
            throw std::runtime_error("Handlers must be registered to a session to perform track actions");
        }

        const auto& request = GetRequest();
        const auto request_stream = request ? request->GetStream() : nullptr;
        if ((status_ != Status::kOk && status_ != Status::kPaused) || !support_new_group_request_ ||
            request_stream == nullptr) {
            return false;
        }

        // Keep the paused forwarding state. A new-group request must not resume the publisher.
        session->SendRequestUpdate(
          request_stream, TrackHash(GetFullTrackName()), group_id, GetSubscriberPriority(), status_ == Status::kOk);

        return true;
    }

    void SubscribeTrackHandler::RequestOkReceived(const messages::Parameters& params)
    {
        // SUBSCRIBE request OK itself is SUBSCRIBE_OK, so any RequestOk will be REQUEST_UPDATE_OK.
        messages::ValidateParameters(params,
                                     {
                                       messages::ParameterType::kExpires,
                                       messages::ParameterType::kLargestObject,
                                     });
        // TODO: EXPIRES
        // TODO: LARGEST_OBJECT
    }

    Reply<messages::Parameters, ErrorCode> SubscribeTrackHandler::RequestUpdateReceived(
      const messages::Parameters& params)
    {
        if (IsPublisherInitiated()) {
            // Publish can rev keys but nothing else.
            messages::ValidateParameters(params,
                                         {
                                           messages::ParameterType::kAuthorizationToken,
                                         });
            // TODO: AUTHORIZATION_TOKEN
            return messages::Parameters{};
        }

        throw messages::ProtocolViolationException("Unexpected REQUEST_UPDATE");
    }

} // namespace quicr
