#pragma once

#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

#include "aeronet/native-handle.hpp"
#include "aeronet/transport-result.hpp"
#include "aeronet/zerocopy.hpp"

namespace aeronet {

class File;

// Backend feature detection, hoisted to namespace-scope concepts rather than inline requires-expressions in the
// operations of TransportBackend: MSVC has been observed to misevaluate a requires-expression referencing a
// multi-argument member (here sendFile's mutable std::size_t& offset) in the lambdas they used to be (reproduced on
// Windows CI, PR #686/#687).
template <typename Backend>
concept HasSendFile = requires(Backend& backend, const File& file, std::size_t& offset, std::size_t count) {
  { backend.sendFile(file, offset, count) } -> std::same_as<TransportResult>;
};

template <typename Backend>
concept HasSupportsSendfile = requires(const Backend& backend) {
  { backend.supportsSendfile() } -> std::same_as<bool>;
};

/// Shared non-virtual state for socket-backed transports.
class SocketTransportState {
 protected:
  SocketTransportState() noexcept = default;

  explicit SocketTransportState(NativeHandle fd) noexcept : _fd(fd) {}

  /// Non-blocking write of the bytes as they are on the socket.
  [[nodiscard]] TransportResult socketWrite(std::string_view data) const;

  /// Scatter write using writev - single syscall for two buffers.
  TransportResult socketWrite(std::string_view firstBuf, std::string_view secondBuf);

  /// Gather write using writev / WSASend. With 'moreFollows', another write follows at once (see
  /// PlainTransport::writeBeforeMore()).
  [[nodiscard]] TransportResult socketWrite(std::span<const std::string_view> buffers, bool moreFollows = false) const;

  /// Send a file region straight to the socket with sendfile(2), advancing 'offset' by the bytes sent. The end of the
  /// file is an error: the region was within the file when its length was announced.
  [[nodiscard]] TransportResult socketSendFile(const File& file, std::size_t& offset, std::size_t count) const;

  NativeHandle _fd{kInvalidHandle};
};

// Plain transport directly operates on a non-blocking fd.
// Supports MSG_ZEROCOPY writes on Linux (see writeZerocopy()).
class PlainTransport final : public SocketTransportState {
 public:
  using TransportResult = aeronet::TransportResult;

  explicit PlainTransport(NativeHandle fd) noexcept : SocketTransportState(fd) {}

  TransportResult read(char* buf, std::size_t len);

  TransportResult write(std::string_view data) { return socketWrite(data); }

  /// Scatter write using writev - single syscall for two buffers.
  TransportResult write(std::string_view firstBuf, std::string_view secondBuf) {
    return socketWrite(firstBuf, secondBuf);
  }

  /// Gather write using writev / WSASend.
  TransportResult write(std::span<const std::string_view> buffers) { return socketWrite(buffers); }

  /// Gather write of output that another write (or sendFile()) follows at once: on Linux, its last partial segment is
  /// held to be completed by the next write (MSG_MORE). It does what TCP_CORK would, without its two system calls.
  TransportResult writeBeforeMore(std::span<const std::string_view> buffers) { return socketWrite(buffers, true); }

  /// Zero-copy sendfile(2) of a file region straight to the socket (no user-space copy, except on Windows).
  TransportResult sendFile(const File& file, std::size_t& offset, std::size_t count) {
    return socketSendFile(file, offset, count);
  }

#ifdef AERONET_LINUX
  /// Gather write of 'buffers' (at most ZeroCopyState::kMaxBuffers) with MSG_ZEROCOPY: the socket must have SO_ZEROCOPY
  /// (EnableZeroCopy()), and the caller keeps the written bytes alive and unchanged until the completion of the send
  /// (see zerocopy()).
  ZerocopySendResult writeZerocopy(std::span<const std::string_view> buffers) { return _zerocopy.send(_fd, buffers); }

  /// Reads the completion notifications of the zerocopy sends available in the socket error queue.
  ZerocopyCompletions pollZerocopyCompletions() noexcept { return _zerocopy.pollCompletions(_fd); }
#endif

  /// Sequence numbers of the zerocopy sends of this socket, and their completion.
  [[nodiscard]] const ZeroCopyState& zerocopy() const noexcept { return _zerocopy; }

 private:
  ZeroCopyState _zerocopy;
};

class ErasedTransportBackend {
 protected:
  explicit ErasedTransportBackend(const void* operations) noexcept : _operations(operations) {}

 private:
  friend class Transport;

  const void* _operations;
};

template <typename Backend, TransportKind Kind = TransportKind::Custom>
class TransportBackend;

/// Final owning transport with inline plain storage and erased TLS/custom dispatch.
///
/// Plain I/O is stored directly in this object and takes a predictable variant-index branch. TLS and custom/test
/// backends remain out of line behind one cached operation table per concrete type, keeping OpenSSL out of this module
/// and preserving optional TLS builds.
class Transport final {
 public:
  Transport() noexcept = default;

  /// Construct an inline plain socket transport without allocating a backend.
  explicit Transport(NativeHandle fd) noexcept : _storage(std::in_place_type<PlainTransport>, fd) {}

  template <typename Backend>
    requires std::derived_from<Backend, ErasedTransportBackend>
  explicit Transport(std::unique_ptr<Backend> backend) noexcept {
    setBackend(std::move(backend));
  }

  Transport(const Transport&) = delete;
  Transport& operator=(const Transport&) = delete;

  Transport(Transport&& rhs) noexcept : _storage(std::move(rhs._storage)) { rhs.reset(); }

  Transport& operator=(Transport&& rhs) noexcept {
    if (this != &rhs) [[likely]] {
      _storage = std::move(rhs._storage);
      rhs.reset();
    }
    return *this;
  }

  template <typename Backend>
    requires std::derived_from<Backend, ErasedTransportBackend>
  Transport& operator=(std::unique_ptr<Backend> backend) noexcept {
    setBackend(std::move(backend));
    return *this;
  }

  ~Transport() = default;

  /// Create a non-owning transport view for a custom backend.
  template <typename Backend>
    requires std::derived_from<Backend, ErasedTransportBackend>
  [[nodiscard]] static Transport Borrow(Backend& backend) noexcept {
    static_assert(Backend::transportKind == TransportKind::Custom);
    Transport transport;
    transport.setBorrowedBackend(backend);
    return transport;
  }

  /// Destroy the current transport state and become empty.
  void reset() noexcept { _storage.emplace<std::monostate>(); }  // NOLINT(bugprone-exception-escape)

  [[nodiscard]] explicit operator bool() const noexcept { return _storage.index() != kEmptyIndex; }

  [[nodiscard]] TransportKind kind() const noexcept;
  [[nodiscard]] bool isPlain() const noexcept { return _storage.index() == kPlainIndex; }
  [[nodiscard]] bool isTls() const noexcept {
    return _storage.index() == kBackendIndex && operations().kind == TransportKind::Tls;
  }

  template <typename Backend>
  [[nodiscard]] Backend* get() noexcept;

  template <typename Backend>
  [[nodiscard]] const Backend* get() const noexcept;

  // Non-blocking read. Zero bytes with no hint means orderly close.
  TransportResult read(char* buf, std::size_t len) {
    assert(*this);
    if (_storage.index() == kPlainIndex) [[likely]] {
      return plainBackend()->read(buf, len);
    }
    return operations().read(erasedBackend(), buf, len);
  }

  // Non-blocking write.
  TransportResult write(std::string_view data) {
    assert(*this);
    if (_storage.index() == kPlainIndex) [[likely]] {
      return plainBackend()->write(data);
    }
    return operations().write(erasedBackend(), data);
  }

  // Non-blocking ordered scatter write across two buffers.
  TransportResult write(std::string_view firstBuf, std::string_view secondBuf) {
    assert(*this);
    if (_storage.index() == kPlainIndex) [[likely]] {
      return plainBackend()->write(firstBuf, secondBuf);
    }
    return operations().writeTwo(erasedBackend(), firstBuf, secondBuf);
  }

  // Non-blocking ordered gather write.
  TransportResult write(std::span<const std::string_view> buffers) {
    assert(*this);
    if (_storage.index() == kPlainIndex) [[likely]] {
      return plainBackend()->write(buffers);
    }
    return operations().writeMany(erasedBackend(), buffers);
  }

  /// Whether this transport can transfer a file region straight to the socket.
  [[nodiscard]] bool supportsSendfile() const noexcept {
    assert(*this);
    return _storage.index() == kPlainIndex || operations().supportsSendfile(erasedBackend());
  }

  /// Zero-copy transfer of a file region when supportsSendfile() is true.
  TransportResult sendFile(const File& file, std::size_t& offset, std::size_t count) {
    assert(*this);
    if (_storage.index() == kPlainIndex) [[likely]] {
      return plainBackend()->sendFile(file, offset, count);
    }
    return operations().sendFile(erasedBackend(), file, offset, count);
  }

  [[nodiscard]] bool handshakeDone() const noexcept {
    assert(*this);
    return _storage.index() == kPlainIndex || operations().handshakeDone(erasedBackend());
  }

  [[nodiscard]] bool hasPendingReadData() const noexcept {
    assert(*this);
    return _storage.index() != kPlainIndex && operations().hasPendingReadData(erasedBackend());
  }

  using trivially_relocatable = std::true_type;

 private:
  struct Operations {
    TransportResult (*read)(ErasedTransportBackend*, char*, std::size_t);
    TransportResult (*write)(ErasedTransportBackend*, std::string_view);
    TransportResult (*writeTwo)(ErasedTransportBackend*, std::string_view, std::string_view);
    TransportResult (*writeMany)(ErasedTransportBackend*, std::span<const std::string_view>);
    TransportResult (*sendFile)(ErasedTransportBackend*, const File&, std::size_t&, std::size_t);
    bool (*supportsSendfile)(const ErasedTransportBackend*) noexcept;
    bool (*handshakeDone)(const ErasedTransportBackend*) noexcept;
    bool (*hasPendingReadData)(const ErasedTransportBackend*) noexcept;
    TransportKind kind;
  };

  struct BackendDeleter {
    void operator()(ErasedTransportBackend* backend) const noexcept {
      assert(destroy != nullptr);
      destroy(backend);
    }

    void (*destroy)(ErasedTransportBackend*) noexcept {nullptr};
  };

  using BackendPtr = std::unique_ptr<ErasedTransportBackend, BackendDeleter>;
  using Storage = std::variant<std::monostate, PlainTransport, BackendPtr>;

  static_assert(std::is_nothrow_move_constructible_v<Storage>);
  static_assert(std::is_nothrow_move_assignable_v<Storage>);

  template <typename Backend, TransportKind Kind>
  friend class TransportBackend;

  template <typename Backend, TransportKind Kind>
  [[nodiscard]] static const Operations& OperationsFor() noexcept;

  static constexpr std::size_t kEmptyIndex = 0;
  static constexpr std::size_t kPlainIndex = 1;
  static constexpr std::size_t kBackendIndex = 2;

  [[nodiscard]] PlainTransport* plainBackend() noexcept { return std::get_if<PlainTransport>(&_storage); }
  [[nodiscard]] const PlainTransport* plainBackend() const noexcept { return std::get_if<PlainTransport>(&_storage); }

  [[nodiscard]] ErasedTransportBackend* erasedBackend() noexcept {
    BackendPtr* backend = std::get_if<BackendPtr>(&_storage);
    assert(backend != nullptr);
    return backend->get();
  }

  [[nodiscard]] const ErasedTransportBackend* erasedBackend() const noexcept {
    const BackendPtr* backend = std::get_if<BackendPtr>(&_storage);
    assert(backend != nullptr);
    return backend->get();
  }

  [[nodiscard]] const Operations& operations() const noexcept {
    assert(_storage.index() == kBackendIndex);
    return *static_cast<const Operations*>(erasedBackend()->_operations);
  }

  template <typename Backend>
  void setBackend(std::unique_ptr<Backend> backend) noexcept {  // NOLINT(bugprone-exception-escape)
    assert(backend);
    static_assert(Backend::transportKind == TransportKind::Tls || Backend::transportKind == TransportKind::Custom);
    using BackendBase = TransportBackend<Backend, Backend::transportKind>;
    auto destroy = [](ErasedTransportBackend* erased) noexcept {
      std::default_delete<Backend>{}(static_cast<Backend*>(static_cast<BackendBase*>(erased)));
    };
    _storage.template emplace<BackendPtr>(static_cast<ErasedTransportBackend*>(backend.release()),
                                          BackendDeleter{destroy});
  }

  template <typename Backend>
  void setBorrowedBackend(Backend& backend) noexcept {  // NOLINT(bugprone-exception-escape)
    auto retain = [](ErasedTransportBackend*) noexcept {};
    _storage.template emplace<BackendPtr>(static_cast<ErasedTransportBackend*>(&backend), BackendDeleter{retain});
  }

  Storage _storage;
};

/// CRTP base for TLS and custom/test transport backends.
/// Production plain sockets deliberately do not use this table and are dispatched directly by Transport.
template <typename Backend, TransportKind Kind>
class TransportBackend : public ErasedTransportBackend {
 public:
  using TransportResult = aeronet::TransportResult;
  static constexpr TransportKind transportKind = Kind;

 protected:
  TransportBackend() noexcept : ErasedTransportBackend(&Transport::OperationsFor<Backend, Kind>()) {
    static_assert(Kind == TransportKind::Tls || Kind == TransportKind::Custom);
  }

 private:
  friend class Transport;

  [[nodiscard]] static Backend& Get(ErasedTransportBackend* erased) noexcept {
    return static_cast<Backend&>(*static_cast<TransportBackend*>(erased));
  }

  [[nodiscard]] static const Backend& Get(const ErasedTransportBackend* erased) noexcept {
    return static_cast<const Backend&>(*static_cast<const TransportBackend*>(erased));
  }

  // The entries of the operation table of Transport: they forward to the backend, with a default behavior for the
  // members that it does not define.

  static TransportResult Read(ErasedTransportBackend* erased, char* buf, std::size_t len) {
    return Get(erased).read(buf, len);
  }

  static TransportResult Write(ErasedTransportBackend* erased, std::string_view data) {
    return Get(erased).write(data);
  }

  static TransportResult WriteTwo(ErasedTransportBackend* erased, std::string_view firstBuf,
                                  std::string_view secondBuf) {
    Backend& backend = Get(erased);
    if constexpr (requires { backend.write(firstBuf, secondBuf); }) {
      return backend.write(firstBuf, secondBuf);
    } else {
      TransportResult result = backend.write(firstBuf);
      if (result.want != TransportHint::None || result.bytesProcessed < firstBuf.size()) {
        return result;
      }
      if (!secondBuf.empty()) {
        const auto [bytesWritten, want] = backend.write(secondBuf);
        result.bytesProcessed += bytesWritten;
        result.want = want;
      }
      return result;
    }
  }

  static TransportResult WriteMany(ErasedTransportBackend* erased, std::span<const std::string_view> buffers) {
    Backend& backend = Get(erased);
    if constexpr (requires { backend.write(buffers); }) {
      return backend.write(buffers);
    } else {
      TransportResult result;
      for (const std::string_view buffer : buffers) {
        if (buffer.empty()) {
          continue;
        }
        const auto [bytesWritten, want] = backend.write(buffer);
        result.bytesProcessed += bytesWritten;
        result.want = want;
        if (want != TransportHint::None || bytesWritten < buffer.size()) {
          break;
        }
      }
      return result;
    }
  }

  static TransportResult SendFile([[maybe_unused]] ErasedTransportBackend* erased, [[maybe_unused]] const File& file,
                                  [[maybe_unused]] std::size_t& offset, [[maybe_unused]] std::size_t count) {
    if constexpr (HasSendFile<Backend>) {
      return Get(erased).sendFile(file, offset, count);
    } else {
      return {0, TransportHint::Error};
    }
  }

  static bool SupportsSendfile([[maybe_unused]] const ErasedTransportBackend* erased) noexcept {
    if constexpr (HasSupportsSendfile<Backend>) {
      return Get(erased).supportsSendfile();
    } else {
      return false;
    }
  }

  static bool HandshakeDone(const ErasedTransportBackend* erased) noexcept {
    const Backend& backend = Get(erased);
    if constexpr (requires { backend.handshakeDone(); }) {
      return backend.handshakeDone();
    } else {
      return true;
    }
  }

  static bool HasPendingReadData(const ErasedTransportBackend* erased) noexcept {
    const Backend& backend = Get(erased);
    if constexpr (requires { backend.hasPendingReadData(); }) {
      return backend.hasPendingReadData();
    } else {
      return false;
    }
  }
};

template <typename Backend, TransportKind Kind>
const Transport::Operations& Transport::OperationsFor() noexcept {
  using BackendBase = TransportBackend<Backend, Kind>;
  static constexpr Operations kOperations{
      .read = BackendBase::Read,
      .write = BackendBase::Write,
      .writeTwo = BackendBase::WriteTwo,
      .writeMany = BackendBase::WriteMany,
      .sendFile = BackendBase::SendFile,
      .supportsSendfile = BackendBase::SupportsSendfile,
      .handshakeDone = BackendBase::HandshakeDone,
      .hasPendingReadData = BackendBase::HasPendingReadData,
      .kind = Kind,
  };
  return kOperations;
}

template <typename Backend>
Backend* Transport::get() noexcept {
  if constexpr (std::is_same_v<Backend, PlainTransport>) {
    return isPlain() ? plainBackend() : nullptr;
  } else {
    if (_storage.index() != kBackendIndex || operations().kind != Backend::transportKind) {
      return nullptr;
    }
    if (erasedBackend()->_operations != &OperationsFor<Backend, Backend::transportKind>()) {
      return nullptr;
    }
    using BackendBase = TransportBackend<Backend, Backend::transportKind>;
    return static_cast<Backend*>(static_cast<BackendBase*>(erasedBackend()));
  }
}

template <typename Backend>
const Backend* Transport::get() const noexcept {
  return const_cast<Transport*>(this)->get<Backend>();
}

#if INTPTR_MAX == INT64_MAX
static_assert(sizeof(Transport) ==
              ((sizeof(NativeHandle) == sizeof(void*)) ? 4UL * sizeof(void*) : 3UL * sizeof(void*)));
#endif

}  // namespace aeronet
