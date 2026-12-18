// SPDX-FileCopyrightText: Copyright (c) 2024 Cisco Systems
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

#include <moq/name.hpp>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace quicr {

    using TrackNamespace = moq::Namespace;
    using FullTrackName = moq::FullTrackName;

    /// @brief Cached hashes for a full track name and its components.
    struct TrackHash
    {
        std::uint64_t track_namespace_hash = 0; ///< Ordered hash of the namespace tuple.
        std::uint64_t track_name_hash = 0;      ///< Hash of the track-name bytes.
        std::uint64_t track_fullname_hash = 0;  ///< Combined namespace and track-name hash.

        /// @brief Compute component and combined hashes for a full track name.
        /// @param ftn Full track name to hash.
        TrackHash(const FullTrackName& ftn) noexcept
          : track_namespace_hash{ moq::hash(ftn.name_space()) }
          , track_name_hash{ moq::hash(ftn.name()) }
          , track_fullname_hash(moq::hash(ftn))
        {
        }

        /// @brief Copy cached track hashes.
        /// @param other Hash object to copy.
        TrackHash(const TrackHash& other) = default;

        /// @brief Copy-assign cached track hashes.
        /// @param other Hash object to copy.
        /// @return This hash object.
        TrackHash& operator=(const TrackHash& other) = default;
    };
}
