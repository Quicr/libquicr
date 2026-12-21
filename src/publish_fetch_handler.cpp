// SPDX-FileCopyrightText: Copyright (c) 2025 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#include "quicr/handlers/publish_fetch_handler.h"

#include "quicr/session.h"
#include "request.h"
#include "stream.h"

namespace quicr {
    PublishFetchHandler::PublishFetchHandler(const FullTrackName& full_track_name,
                                             uint8_t priority,
                                             messages::GroupOrder group_order,
                                             uint32_t ttl)
      : PublishTrackHandler(full_track_name, TrackMode::kStream, priority, priority, ttl)
      , group_order_(group_order)
      , serialization_state_(group_order)
    {
    }

    PublishTrackHandler::PublishObjectStatus PublishFetchHandler::PublishObject(
      const ObjectHeaders& object_headers,
      const BytesSpan data,
      [[maybe_unused]] std::optional<messages::StreamHeaderProperties> stream_mode)
    {
        std::lock_guard lock(binding_operation_mutex_);

        if (closed_) {
            return PublishObjectStatus::kFetchClosed;
        }

        auto session = GetSession().lock();

        if (!session) {
            return PublishObjectStatus::kInternalError;
        }

        bool is_stream_header_needed{ !sent_first_header_ };
        if (is_stream_header_needed) {
            serialization_state_ = messages::FetchObjectSerializationState(group_order_);
        }

        const auto& request = GetRequest();
        const auto request_stream = request ? request->GetStream() : nullptr;
        if (!request_stream) {
            return PublishTrackHandler::PublishObjectStatus::kNoSubscribers;
        }
        const auto connection = request_stream->GetConnection();

        Transport::EnqueueFlags eflags;

        std::uint16_t ttl = object_headers.ttl.has_value() ? object_headers.ttl.value() : default_ttl_;
        object_msg_buffer_.clear();

        eflags.use_reliable = true;

        if (is_stream_header_needed) {
            eflags.close_stream = false;
            eflags.clear_tx_queue = true;
            eflags.use_reset = false;

            stream_ =
              session->CreateStream(std::static_pointer_cast<PublishFetchHandler>(shared_from_this()), connection);

            messages::FetchHeader fetch_hdr;
            fetch_hdr.request_id = request->request_id;
            object_msg_buffer_ << fetch_hdr;

            auto result = session->Enqueue(
              connection,
              stream_,
              std::make_shared<std::vector<uint8_t>>(object_msg_buffer_.begin(), object_msg_buffer_.end()),
              GetPublishObjectPriority(),
              ttl,
              eflags);

            object_msg_buffer_.clear();
            eflags.close_stream = false;
            eflags.clear_tx_queue = false;
            eflags.use_reset = false;

            if (!result) {
                closed_ = true;
                return PublishObjectStatus::kFetchClosed;
            }
            sent_first_header_ = true;
        }

        auto next_serialization_state = serialization_state_;
        auto object = next_serialization_state.Encode(
          object_headers, object_headers.priority.value_or(GetPublisherPriority()), data);
        object_msg_buffer_ << object;

        auto result =
          session->Enqueue(connection,
                           stream_,
                           std::make_shared<std::vector<uint8_t>>(object_msg_buffer_.begin(), object_msg_buffer_.end()),
                           GetPublishObjectPriority(),
                           ttl,
                           eflags);

        if (!result) {
            closed_ = true;
            return PublishObjectStatus::kFetchClosed;
        }
        serialization_state_ = std::move(next_serialization_state);

        return PublishTrackHandler::PublishObjectStatus::kOk;
    }

    void PublishFetchHandler::EndFetch(bool completed)
    {
        if (closed_) {
            return;
        }

        closed_ = true;

        if (stream_ == nullptr) {
            return;
        }

        auto session = GetSession().lock();
        if (!session) {
            return;
        }

        if (!completed) {
            session->ResetSubgroup(stream_);
            stream_.reset();
            return;
        }

        Transport::EnqueueFlags eflags;
        eflags.use_reliable = true;
        eflags.close_stream = true;
        eflags.use_reset = false;

        const auto connection = stream_->GetConnection();
        session->Enqueue(connection, stream_, {}, GetPublishObjectPriority(), default_ttl_, eflags);

        stream_.reset();
    }
}
