// SPDX-FileCopyrightText: Copyright (c) 2026 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#include "quicr/handlers/publish_namespace_handler.h"
#include "quicr/messages/parameters.h"
#include "quicr/session.h"

quicr::PublishNamespaceHandler::PublishNamespaceHandler(const TrackNamespace& prefix)
  : TrackHandler(FullTrackName{ prefix, "" })
  , prefix_(prefix)
{
}

void
quicr::PublishNamespaceHandler::StatusChanged(Status)
{
}

void
quicr::PublishNamespaceHandler::RequestOkReceived([[maybe_unused]] const messages::Parameters& params)
{
    // TODO: should we messages::ValidateParameters(params, {});
    SetStatus(Status::kOk);
}

quicr::Reply<quicr::messages::Parameters, quicr::ErrorCode>
quicr::PublishNamespaceHandler::RequestUpdateReceived(const messages::Parameters&)
{
    // TODO: See moq-wg #1769.
    throw messages::ProtocolViolationException("Unexpected REQUEST_UPDATE");
}
