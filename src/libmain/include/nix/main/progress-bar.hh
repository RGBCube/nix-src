#pragma once
///@file

#include "nix/util/logging.hh"
#include "nix/util/ref.hh"

namespace nix {

class Store;
struct MissingPaths;

std::unique_ptr<Logger> makeProgressBar();

/**
 * Create a multi-line progress indicator (`--log-format tui`).
 */
std::unique_ptr<Logger> makeProgressIndicator();

/**
 * Create a dependency-tree progress indicator (`--log-format tui-tree`).
 */
std::unique_ptr<Logger> makeTreeProgressIndicator();

/**
 * Tell the progress indicator which store is being used, so that it
 * can query it for information about active builds. The progress
 * indicator only keeps a weak reference to the store.
 */
void setProgressBarStore(ref<Store> store);

/**
 * Inform the progress indicator of derivations and store paths that
 * are about to be built or substituted (e.g. from `queryMissing()`),
 * so tree-based loggers can populate the dependency graph upfront.
 */
void notifyProgressBarMissing(ref<Store> store, const MissingPaths & missing);

} // namespace nix
