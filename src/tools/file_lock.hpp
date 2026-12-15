// file_lock.hpp - process-wide serialization for file mutations.
//
// Subagents run on their own threads and may work in the same tree at the same
// time (several `complete_step` calls in one reply are spawned in parallel).
// Without a shared lock two of them can read-modify-write the same file and one
// edit is silently lost. Reads stay lock-free; every MUTATION (write_file,
// edit_file, remove_file, file_regex) takes this one recursive mutex for the
// duration of its read-check-write sequence.
#pragma once

#include <mutex>

namespace fs {

std::recursive_mutex& file_write_mutex();

}  // namespace fs
