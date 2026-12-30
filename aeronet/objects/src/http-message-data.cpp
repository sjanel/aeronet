#include "aeronet/http-message-data.hpp"

#include <cassert>
#include <cerrno>
#include <cstddef>
#include <span>
#include <utility>

#include "aeronet/embedded-payload.hpp"
#include "aeronet/file-payload.hpp"
#include "aeronet/file.hpp"
#include "aeronet/http-payload.hpp"
#include "aeronet/raw-chars.hpp"
#include "aeronet/system-error.hpp"

namespace aeronet {

HttpMessageData::FileInlining HttpMessageData::inlineFilePayload(bool mayWaitForDisk) {
  assert(hasFilePayload());
  // Moved out first: the payload object lives where the file bytes go.
  FilePayload filePayload = std::move(*payload()->getIfFilePayload());
  destroyPayload();
  if (filePayload.length == 0) {
    return FileInlining::Complete;
  }
  _buf.ensureAvailableCapacity(filePayload.length);
  const std::span<std::byte> dst(reinterpret_cast<std::byte*>(_buf.end()), filePayload.length);
  std::size_t nbRead = mayWaitForDisk ? File::kNotLoaded : filePayload.file.readLoadedAt(dst, filePayload.offset);
  if (nbRead == File::kNotLoaded) {
    if (!mayWaitForDisk && (errno == error::kWouldBlock || errno == EOPNOTSUPP)) {
      const std::size_t msgSize = _buf.size();
      EmbeddedPayload::Emplace(_buf, HttpPayload(std::move(filePayload)));
      setPayloadFootprint(_buf.size() - msgSize);
      return FileInlining::NotLoaded;
    }
    nbRead = filePayload.file.readAt(dst, filePayload.offset);
    if (nbRead == File::kError) [[unlikely]] {
      return FileInlining::Incomplete;  // logged by readAt()
    }
  }
  _buf.addSize(nbRead);
  return nbRead == filePayload.length ? FileInlining::Complete : FileInlining::Incomplete;
}

}  // namespace aeronet
