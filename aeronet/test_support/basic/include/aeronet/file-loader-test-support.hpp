#pragma once

#include <cstddef>
#include <thread>

#include "aeronet/chrono-lite.hpp"
#include "aeronet/file-loader.hpp"
#include "aeronet/vector.hpp"

namespace aeronet::test {

using FileRequesters = vector<internal::FileLoader::Requester>;

// Collects the requesters of the loads done until there are 'nbRequesters' of them, or 5 s elapsed.
inline FileRequesters TakeLoaded(internal::FileLoader& loader, std::size_t nbRequesters) {
  FileRequesters requesters;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
  while (requesters.size() < nbRequesters && std::chrono::steady_clock::now() < deadline) {
    if (loader.hasLoaded()) {
      loader.resumeLoaded(
          [](void* pRequesters, const internal::FileLoader::Requester& requester) {
            static_cast<FileRequesters*>(pRequesters)->push_back(requester);
          },
          &requesters);
    } else {
      std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
  }
  return requesters;
}

}  // namespace aeronet::test
