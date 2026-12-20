#pragma once

#include <filesystem>
#include <string_view>

namespace rex {
class Runtime;
}

namespace gta4::button_prompts {

// Builds (or reuses) a controller-specific shadow xbox360.rpf without mounting
// into a guest runtime, and removes older duplicate prompt archives.
bool PrebuildForVariant(const std::filesystem::path& game_data_root,
                        const std::filesystem::path& cache_root,
                        std::string_view variant = "xbox360");

// Builds (or reuses) a controller-specific shadow xbox360.rpf and redirects
// only that archive path in the guest VFS. The installed archive is read-only.
bool PrepareAndMount(rex::Runtime& runtime, const std::filesystem::path& game_data_root,
                     const std::filesystem::path& cache_root);

}  // namespace gta4::button_prompts
