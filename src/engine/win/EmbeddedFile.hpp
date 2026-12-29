#pragma once

#include <windows.h>

#include <span>

namespace vsm {

// The executable owns the resource memory for the lifetime of the process.
inline std::span<const BYTE> embeddedFile(const wchar_t* name) {
    const auto resource = FindResourceW(nullptr, name, MAKEINTRESOURCEW(10)); // RT_RCDATA
    if (!resource) { return {}; }
    const auto handle = LoadResource(nullptr, resource);
    const auto bytes = handle ? static_cast<const BYTE*>(LockResource(handle)) : nullptr;
    if (!bytes) { return {}; }
    return {bytes, SizeofResource(nullptr, resource)};
}

} // namespace vsm
