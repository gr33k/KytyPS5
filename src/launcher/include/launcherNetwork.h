#pragma once

#include <atomic>

namespace LauncherNetwork {
// The compatibility downloader retries on a worker thread. This permission
// belongs to the launcher profile, never to imported game configurations.
inline std::atomic_bool allowed {false};
}
