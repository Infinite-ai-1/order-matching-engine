#pragma once

// Binary tape format + FNV-1a hashing (CLAUDE.md hard constraint #5:
// "Same inbound tape produces a byte-identical event tape (verified by
// FNV-1a hash of the serialized tape)"). InboundMsg and EngineEvent are
// already fixed 64-byte trivially-copyable PODs (BLUEPRINT.md 1.6), so a
// tape is just a flat file of those records back to back -- no framing,
// no versioning header, byte-for-byte reproducible by construction.
//
// This is tooling (tools/, tests/), not engine/: ordinary file I/O and the
// full standard library are fair game here.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <string>
#include <type_traits>
#include <vector>

#include "types.hpp"

namespace ome::tools {

inline constexpr std::uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
inline constexpr std::uint64_t kFnvPrime = 0x100000001b3ull;

inline std::uint64_t fnv1a(const void* data, std::size_t len) noexcept {
    const auto* bytes = static_cast<const unsigned char*>(data);
    std::uint64_t h = kFnvOffsetBasis;
    for (std::size_t i = 0; i < len; ++i) {
        h ^= bytes[i];
        h *= kFnvPrime;
    }
    return h;
}

template <typename T>
std::uint64_t fnv1a_tape(const std::vector<T>& records) noexcept {
    static_assert(std::is_trivially_copyable_v<T>, "tape records must be trivially copyable");
    return fnv1a(records.data(), records.size() * sizeof(T));
}

// EngineEvent::ts_match is a real TSC stamp as of M4 (engine/tsc.hpp),
// which by design varies run to run -- unlike `seq` (deterministic:
// 1, 2, 3... assigned by the matcher in processing order for a given
// inbound tape, every run). CLAUDE.md hard constraint #5's "byte-
// identical event tape" guarantee is about the DECISION content of the
// tape (kind/side/reason/account/ids/price/qty/seq), not its
// instrumentation -- exactly the same "ts_accept never influences
// matching, and isn't part of what determinism promises" discipline
// BLUEPRINT.md 1.2 already states for Order::ts_accept.
//
// This deliberately never lets an EngineEvent pass through an implicit
// struct-level copy (pass-by-value / return-by-value / operator=): a
// plain field write followed by such a copy has empirically NOT reliably
// propagated through this toolchain before (see project memory,
// "spsc_padding_determinism_bug" -- a struct with trailing padding, this
// same one, whose copy-assignment silently dropped a written field
// depending on the calling context). Operating on raw bytes with memcpy
// into the buffer and memset at a computed offset sidesteps that
// class of bug entirely rather than risking a repeat of it here.
inline std::uint64_t fnv1a_event_tape(const std::vector<ome::EngineEvent>& events) {
    static_assert(sizeof(ome::EngineEvent) == 64);
    std::vector<unsigned char> buf(events.size() * sizeof(ome::EngineEvent));
    for (std::size_t i = 0; i < events.size(); ++i) {
        unsigned char* dst = buf.data() + i * sizeof(ome::EngineEvent);
        std::memcpy(dst, &events[i], sizeof(ome::EngineEvent));
        std::memset(dst + offsetof(ome::EngineEvent, ts_match), 0, sizeof(std::uint64_t));
    }
    return fnv1a(buf.data(), buf.size());
}

template <typename T>
bool read_tape(const std::string& path, std::vector<T>& out) {
    static_assert(std::is_trivially_copyable_v<T>, "tape records must be trivially copyable");
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) return false;
    const std::streamsize bytes = f.tellg();
    if (bytes < 0 || bytes % static_cast<std::streamsize>(sizeof(T)) != 0) return false;
    f.seekg(0);
    out.resize(static_cast<std::size_t>(bytes) / sizeof(T));
    if (!out.empty() && !f.read(reinterpret_cast<char*>(out.data()), bytes)) return false;
    return true;
}

template <typename T>
bool write_tape(const std::string& path, const std::vector<T>& records) {
    static_assert(std::is_trivially_copyable_v<T>, "tape records must be trivially copyable");
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    if (!records.empty() &&
        !f.write(reinterpret_cast<const char*>(records.data()),
                  static_cast<std::streamsize>(records.size() * sizeof(T)))) {
        return false;
    }
    return true;
}

}  // namespace ome::tools
