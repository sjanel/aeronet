#include "aeronet/http-message-data.hpp"

#include <cassert>
#include <cstddef>
#include <span>
#include <utility>

#include "aeronet/file-payload.hpp"
#include "aeronet/file.hpp"
#include "aeronet/http-payload.hpp"
#include "aeronet/raw-chars.hpp"

namespace aeronet {

bool HttpMessageData::inlineFilePayload() {
  assert(hasFilePayload());
  // Moved out first: the payload object lives where the file bytes go.
  const FilePayload filePayload = std::move(*payload()->getIfFilePayload());
  destroyPayload();
  if (filePayload.length == 0) {
    return true;
  }
  _buf.ensureAvailableCapacity(filePayload.length);
  const std::size_t nbRead = filePayload.file.readAt(
      std::span<std::byte>(reinterpret_cast<std::byte*>(_buf.end()), filePayload.length), filePayload.offset);
  if (nbRead == File::kError) [[unlikely]] {
    return false;  // logged by readAt()
  }
  _buf.addSize(nbRead);
  return nbRead == filePayload.length;
}

}  // namespace aeronet
