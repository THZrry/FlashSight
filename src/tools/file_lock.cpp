// file_lock.cpp - process-wide file mutation lock (see the header).
#include "file_lock.hpp"

namespace fs {

std::recursive_mutex& file_write_mutex() {
  static std::recursive_mutex m;
  return m;
}

}  // namespace fs
