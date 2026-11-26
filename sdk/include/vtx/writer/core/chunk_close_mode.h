#pragma once

#include <cstdint>

namespace VTX {
    enum class ChunkCloseMode : uint8_t {
        FirstReached, ///< Close on max frames or max bytes, whichever is reached first (default).
        FrameCount,   ///< Close only when the chunk holds max frames; max bytes is ignored.
        ByteSize,     ///< Close only when the next frame would reach max bytes; max frames is ignored.
    };

} // namespace VTX
