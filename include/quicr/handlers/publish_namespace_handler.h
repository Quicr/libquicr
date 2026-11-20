// SPDX-FileCopyrightText: Copyright (c) 2024 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

#include "quicr/errors.h"
#include "quicr/handlers/track_handler.h"
#include "quicr/track_name.h"

#include <atomic>
#include <memory>

namespace quicr {

    class Session;

    /**
     * @brief Indicate the availability of tracks under a given prefix.
     */
    class PublishNamespaceHandler : public TrackHandler
    {
      public:
        /**
         * @brief  Status codes for the namespace publication
         */
        enum class Status : uint8_t
        {
            kOk = 0,               ///< Namespace is accepted and active.
            kNotConnected,         ///< Session transport is disconnected.
            kNotPublished,         ///< Initial/inactive state.
            kPendingResponse,      ///< Waiting for the peer's response.
            kPublishNotAuthorized, ///< Peer denied publication.
            kSendingDone,          ///< In this state, callbacks will not be called
            kError,                ///< Request failed.
        };

      protected:
        /**
         * @brief Constructs a namespace publisher.
         * @param prefix Namespace prefix to publish.
         */
        explicit PublishNamespaceHandler(const TrackNamespace& prefix);

        /**
         * @brief Notification of status change for the publish namespace request.
         * @param status New status.
         */
        virtual void StatusChanged(Status status);

      public:
        /**
         * @brief Creates a namespace publisher with shared ownership.
         * @param prefix Namespace prefix to publish.
         * @return Shared ownership of the new handler.
         */
        static auto Create(const TrackNamespace& prefix)
        {
            return std::shared_ptr<PublishNamespaceHandler>(new PublishNamespaceHandler(prefix));
        }

        /// @return Borrowed immutable prefix, valid for this handler's lifetime.
        const TrackNamespace& GetPrefix() const noexcept { return prefix_; }

        /**
         * @brief Get the status of the request.
         * @return Current status.
         */
        Status GetStatus() const noexcept { return status_.load(std::memory_order_relaxed); }

      protected:
        /**
         * @brief Set the Publish status
         * @param status Status of the Publish
         * @details Invokes `StatusChanged` even if the value did not change.
         */
        void SetStatus(const Status status) noexcept
        {
            status_.store(status, std::memory_order_relaxed);
            StatusChanged(status);
        }

        /**
         * @brief Handles peer acceptance by entering `kOk`.
         * @param params Response parameters, which are ignored without validation.
         */
        void RequestOkReceived(const messages::Parameters& params) override;

        /**
         * @brief Rejects updates to a namespace publication.
         * @param params Unused update parameters.
         * @return Never returns.
         * @throws messages::ProtocolViolationException Always.
         */
        Reply<messages::Parameters, ErrorCode> RequestUpdateReceived(const messages::Parameters& params) override;

        /**
         * @brief Enters `kError` after a rejected request.
         */
        void RequestError(ErrorCode, std::string) override { SetStatus(Status::kError); }

      private:
        const TrackNamespace prefix_;

        std::atomic<Status> status_{ Status::kNotPublished };

        friend class Session;
    };
}
