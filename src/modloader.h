#pragma once

// Redirects game-relative file opens to files indexed recursively under <gamedir>\\mods.
// Exact/suffix virtual paths are preferred; if none match, a file with the same basename
// can be supplied from any depth, e.g. mods\\Nissan Skyline 2027\\Vehicle files\\VEH_435169_HI.BNDL
// can satisfy a request for VEHICLES\\VEH_435169_HI.BNDL. Init() spawns its own thread.
namespace modloader {

void Init();

// True once the recursive index is ready and the path or its filename has a match.
// Safe to call from other NFS13Fix components after Init().
bool HasOverride(const wchar_t* relativePath);

} // namespace modloader
