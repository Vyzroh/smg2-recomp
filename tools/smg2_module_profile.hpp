#pragma once

// Build profile written next to the native static-recomp module
// (StaticRecompModules/g<DISC_ID>_recomp.stamp) by SMG2RecompPrepare.
// Bump it whenever the module's codegen or compiler flags change: the runner
// compares it on launch and rebuilds a module from an older install so
// upgrading players get the new build instead of keeping a stale one.
namespace smg2 {
inline constexpr const char* kNativeModuleBuildProfile =
    "smg2-native-v5-O2-thinlto-2048-idleopt-fullcode-directcalls";
}  // namespace smg2
