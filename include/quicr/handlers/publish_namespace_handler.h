// SPDX-FileCopyrightText: Copyright (c) 2024 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

#include "quicr/errors.h"
#include "quicr/handlers/track_handler.h"
#include "quicr/track_name.h"

#include <memory>
#include <mutex>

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
            kError,                ///< Request failed; inspect `GetError()`.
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
        constexpr Status GetStatus() const noexcept { return status_; }

        /**
         * @brief Get the error code and reason for the Publish namespace, if any.
         * @return Publish namespace error code and reason.
         */
        std::optional<Error<ErrorCode>> GetError() const noexcept { return error_; }

      protected:
        /**
         * @brief Set the Publish status
         * @param status Status of the Publish
         * @details Entering `kError` without a preceding `SetError()` installs an internal-error
         * fallback, then invokes `StatusChanged` even if the value did not change.
         */
        void SetStatus(const Status status) noexcept
        {
            status_ = status;
            if (status == Status::kError && !error_.has_value()) {
                error_ = Error<ErrorCode>{ ErrorCode::kInternalError, "Unknown error" };
            }

            StatusChanged(status);
        }

        /**
         * @brief Stores an error and transitions to `kError`.
         * @param error Error code and optional reason, copied into the handler.
         */
        void SetError(const Error<ErrorCode>& error)
        {
            error_ = error;
            SetStatus(Status::kError);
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
         * @brief Stores a request error and enters `kError`.
         * @param error_code Peer-provided error code.
         * @param reason Peer-provided reason, moved into the stored error.
         */
        void RequestError(ErrorCode error_code, std::string reason) override
        {
            SetError(Error<ErrorCode>{ error_code, std::move(reason) });
        }

      private:
        const TrackNamespace prefix_;

        Status status_{ Status::kNotPublished };

        std::optional<Error<ErrorCode>> error_{};

        friend class Session;
    };
}
