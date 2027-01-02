// SPDX-License-Identifier: MIT
#pragma once

#include "path.hpp"

#include "buildmode.hpp"
#include "commandrunner.hpp"
#include "directorytree.hpp"
#include "manifest.hpp"

#include <chrono>
#include <cstddef>
#include <exception>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

namespace makebelieve {

class BuildCache;
class BuildCoordinator;

/// @class BuildDirectoryTree
/// A `DirectoryTree` whose contents are the outputs declared in a
/// `build.makebelieve` manifest that lives in another `DirectoryTree`.
///
/// On construction it reads the manifest from a @a source tree and presents
/// one entry per declared `@/output = <action> <argument>` rule. `open` builds
/// an output that is unbuilt or dirty, waiting until the build its
/// @link CommandRunner returned completes. `open` suspends instead of
/// blocking its caller; filesystem backends use that interface. `status`
/// never builds, but for a look that is held, as below: an unbuilt output
/// reports size 1, otherwise the size of its last build.
///
/// What is in a directory output is not known until it is built, nor what is
/// in the directory of outputs a generated manifest fills, though either
/// directory is there from the start, for whatever walks the tree to find. So
/// such an output holds looks there, for a requester, until it is up to date:
/// a status() or open() of anything inside the directory, and an ls() of it or
/// of anything inside it, but not a status() of the directory itself - unless
/// it is a generated manifest's with a file declared in its place, or one it
/// shares with a directory output. The wait is the one an open
/// of that output by the same requester would make: it starts its build if it
/// needs one, joins one under way, gives a build's permit back while that
/// build's command waits, fails with `std::errc::resource_deadlock_would_occur`
/// where it would close a cycle, and otherwise fails as that build does - but
/// for a generated manifest, whose last good rules stand in for it. A look by
/// a build's command depends on that output, as an open of it would. A look by
/// the output's own build is not held, as it would only wait on itself, nor is
/// a status() or ls() on nobody's behalf. One held by several outputs waits on
/// each, outermost first, as building one may declare the next; and a generated
/// manifest that another may declare is itself looked for first, so what holds
/// that look holds this one.
///
/// Each build is one generation of its output, run through a
/// @link BuildCoordinator, which is what an `open` waits through. An open
/// waits for the build under way if the output has not changed since that
/// build started; if it has changed, the open waits for the build after it
/// instead. An output that changes while something waits on its build -
/// whether for that build or the next - has that build abandoned: stopped,
/// its result thrown away, and the next started at once, which everything
/// that waited on either waits for. So nobody is handed what was already out
/// of date before they got it - unless the output keeps changing, when after
/// a few builds abandoned in a row the next is let finish, and those waiting
/// on it get its result. A build nothing waits on - one started only because
/// an input changed - finishes, and is followed by the next. The returned
/// handle pins the bytes and metadata obtained after that wait, even if a later
/// build replaces the output. Opens made by a build's own command (as the
/// coordinator tells them apart) give its permit back while they wait, and one
/// that would wait on a cycle of builds fails with
/// `std::errc::resource_deadlock_would_occur`.
///
/// It then observes @a source for the rest of its life, recording the inputs
/// each build reads, so a change to one of those inputs rebuilds the outputs
/// that depend on it: at once or on the next open, as their BuildMode sets. An
/// output opened before whose build is abandoned is given a new mtime at
/// once, telling subscribers it changed, as is one whose rebuild waits for its
/// next open - unless left unread too long, as the constructor describes; one
/// rebuilt at once tells them as its new content is in place.
/// @a source must outlive this tree. The outputs a build's commands open
/// through this tree are its inputs too, as `@/<path>`: when one goes out of
/// date, so does everything that read it, transitively.
///
/// A `copy @/<path>` rule is served by the tree itself: it waits on that
/// output as an open from the copy's own build would, then takes its bytes.
///
/// A change to `build.makebelieve` itself reloads the rules: a new rule's
/// output appears unbuilt, a removed rule's output disappears (with any
/// directories left empty), and an output whose command changed is rebuilt as
/// if an input had changed. Outputs whose rule is unchanged keep their content.
/// Nor does one whose `%build` alone changed go out of date, or leave the
/// cache: it is only built, or not, as its new mode says from then on.
/// A manifest that cannot be read, or has any line @link Manifest::parse
/// rejects, is not applied: the current rules stay in force until it is fixed.
///
/// A path that more than one rule produces - given the source files and
/// outputs their patterns match right now - or that one rule would make a
/// file while another makes something inside it, is a conflict: it is shown
/// with its placeholder, nothing builds it, and opening it fails with
/// `std::errc::io_error`, until all but one of those rules stop producing it.
/// No rule takes precedence. Every other path is unaffected. Whatever read a
/// path becoming a conflict, or ceasing to be one, is rebuilt as if an input
/// had changed. Wildcards are matched afresh whenever a directory they match
/// in changes, so a conflict comes and goes with the files that make it.
///
/// A `tracing` rule's output is the trace recorded to @link g_tracer (or an
/// empty trace when there is none), served by the tree itself rather than the
/// runner. Every open takes a fresh snapshot, and since that rewrite is caused
/// by the reader it is not announced to subscribers.
///
/// A `status` rule's output is the report @link status_report gives, also
/// served by the tree itself, and building nothing. The tree keeps each build
/// under way - running, or waiting its turn - each output whose last build
/// failed - with what it ran, why it failed and what it wrote to standard
/// error - until it next builds, or its rule goes, and why the latest change
/// to the manifest was rejected, until one is accepted. What it shows changes
/// as builds start and finish, so it is written when read - only if it changed
/// since the last read, which is not announced either. Instead the first change
/// after a read is written, and announced, at once; then nothing is until it is
/// read again. So whatever watches it hears of a change once, however many
/// builds come and go, and rereads it when it likes. An output whose command
/// reads a `status` output gets what it showed then, and is not rebuilt as it
/// changes.
///
/// Given a @link BuildCache, the tree keeps each successful build in it, with
/// a stamp of every input it read: a source file's mtime and size, or the hash
/// of an output's content. On construction it serves every output whose record
/// still holds as already built - the same command, every source input
/// stamped as it is now, every output it read itself restored with the content
/// it read - and drops every other record. An output that goes stale has its
/// record dropped at once, so a record never outlives what it describes. A
/// build that read a source file which changed since is not kept, and nor is a
/// `tracing` or `status` output.
///
/// Subscribers are notified while an internal lock is held, so they must not
/// call `open` from within their callback.
class BuildDirectoryTree : public DirectoryTree {
  // Pimpl not necessary but kind of nice to keep things rebuilding quickly
  class Impl;
  std::unique_ptr<Impl> m_impl;
  [[nodiscard]] bool needs_lookup(const Path& prefix,
                                  const OpenContext& context) const override;

  friend class BuildDirectoryTreeTestUtil;

 public:
  /// Told why a changed manifest was rejected, one problem per line (such as
  /// `build.makebelieve:3: expected ...`) - or why a generated manifest's
  /// latest build was, which rejects only that manifest's change. Called on
  /// the source's watcher thread, or wherever a generated manifest's build
  /// finished.
  using ManifestErrorHandler = std::function<void(const std::string& problems)>;

  /// Told of each build that failed, as @link status_report describes it: a
  /// line naming the output, followed by what it wrote to standard error,
  /// indented - such as `@/foo.txt failed (exit 2): run cc foo.c` - ending in
  /// a newline. Not told of a build stopped before it could finish. Called on
  /// whatever thread finished the build, before anything waiting on it is
  /// released.
  ///
  /// Also told of each path that comes to be claimed by more than one rule,
  /// or by different rules than it was, as @link status_report describes it
  /// - but not of one that stops being claimed by more than one. Called on
  /// the source's watcher thread, or on the constructing thread for those
  /// there are from the start.
  ///
  /// Also told, once until it next settles or its rule changes, of an output
  /// left out of date because something it reads changed during each of several
  /// builds in a row, as when its command writes a file it reads. That is not
  /// in @link status_report. Called as for a build that failed.
  using BuildFailureHandler = std::function<void(const std::string& report)>;

  /// How long a build of a `BuildMode::predicted` output that nobody waited on
  /// may go unread before that output stops being rebuilt unasked, unless told.
  static constexpr std::chrono::milliseconds k_default_unread_timeout =
      std::chrono::minutes(1);

  /// The name of a manifest, unless told.
  static constexpr std::string_view k_default_manifest = "build.makebelieve";

  /// Builds the outputs declared in the file @a manifest of @a source,
  /// delegating each command to @a runner - any callable convertible to a
  /// @link CommandRunner. Throws `std::runtime_error` describing the problems
  /// if the manifest is missing, cannot be read or has lines it cannot
  /// accept; later problems of that kind go to @a on_manifest_error, if
  /// given, except that a manifest removed later leaves an empty tree until it
  /// is written back. Builds are kept in @a cache, if given, and restored from
  /// it. Each build that fails is told to @a on_build_failure, if given.
  /// Builds each output unasked as its `%build` in the manifest says, or
  /// otherwise as @a mode does:
  ///
  /// - `BuildMode::requested`: an output whose input changes is marked out of
  ///   date, and if it was opened before, given a new mtime, which tells its
  ///   subscribers it changed - but it is built only when opened. Nor is a
  ///   failure retried until then. The exception is a generated manifest,
  ///   which is always kept up to date, as what it declares depends on it.
  /// - `BuildMode::predicted`: an output opened at least once is rebuilt -
  ///   or its failed build retried - whenever its inputs change, until a
  ///   build of it that nobody waited on goes unread for @a unread_timeout.
  ///   From then on it is only marked out of date, until it is next opened,
  ///   with no new mtime: its subscribers were told it changed when the
  ///   build they left unread was published. Any open counts as a read, a
  ///   build's included, so what a rebuilt output reads is kept up to date
  ///   with it.
  /// - `BuildMode::all`: as `BuildMode::predicted` until start() is called,
  ///   then built and kept so without being opened, as start() describes.
  /// - `BuildMode::once`: as `BuildMode::requested`, except that an output
  ///   whose build failed is not built again on open until its inputs or rule
  ///   change: the open fails as the build did. That goes for every output of
  ///   the tree, whatever its `%build`; and one whose `%build` is `predicted`
  ///   is built only when opened too, as nothing is built for later reads.
  ///
  /// Builds started unasked are nobody's request, so builds that someone does
  /// open overtake them in the coordinator's line for a permit.
  /// @pre @a source outlives this tree; it is observed for its whole life.
  /// @pre @a cache, if given, outlives this tree.
  BuildDirectoryTree(
      const DirectoryTree& source,
      CommandRunner runner,
      ManifestErrorHandler on_manifest_error = {},
      BuildCache* cache = nullptr,
      BuildFailureHandler on_build_failure = {},
      BuildMode mode = BuildMode::predicted,
      std::chrono::milliseconds unread_timeout = k_default_unread_timeout,
      Path manifest = k_default_manifest);

  /// As above, but running and waiting on builds through @a coordinator
  /// rather than one of its own, which places no limit on how many run at
  /// once and attributes no request to any build.
  /// @pre @a coordinator outlives this tree.
  BuildDirectoryTree(
      const DirectoryTree& source,
      CommandRunner runner,
      BuildCoordinator& coordinator,
      ManifestErrorHandler on_manifest_error = {},
      BuildCache* cache = nullptr,
      BuildFailureHandler on_build_failure = {},
      BuildMode mode = BuildMode::predicted,
      std::chrono::milliseconds unread_timeout = k_default_unread_timeout,
      Path manifest = k_default_manifest);

  /// Cancels every build still under way and waits for each to complete, so
  /// no build outlives the tree.
  ~BuildDirectoryTree() override;

  BuildDirectoryTree(const BuildDirectoryTree&) = delete;
  BuildDirectoryTree& operator=(const BuildDirectoryTree&) = delete;
  BuildDirectoryTree(BuildDirectoryTree&&) = delete;
  BuildDirectoryTree& operator=(BuildDirectoryTree&&) = delete;

  /// The entry at @a path, once no output holds a look at it.
  /// Asked for a requester that is the command of one of our builds, as
  /// @a context says - through the mount - that build depends on what is
  /// there, as on a source path: an output's content, that a directory is
  /// there, or that nothing is. One that looked up an output still to be built
  /// saw what it was before, so goes out of date once it is built - unless it
  /// then opened it, which waits for that build.
  [[nodiscard]] StatusSender status(Path path, const OpenContext& context = {})
      const override;

  /// The entries of the directory at @a path, once no output holds a
  /// listing of it. Asked for the command of one of our builds, as for
  /// status(), that build depends on them too.
  [[nodiscard]] ListSender ls(Path path,
                              const OpenContext& context = {}) const override;

  /// The entry at @a path as it is now, as status() gives it but without
  /// waiting for any output that holds a look at it - and so maybe as it was
  /// before that is built. Recorded as status() records it.
  [[nodiscard]] std::expected<EntryInfo, std::error_code> status_sync(
      const Path& path,
      const OpenContext& context = {}) const;

  /// The entries of the directory at @a path as they are now, as status_sync()
  /// is to status().
  [[nodiscard]] std::expected<std::vector<TreeEntry>, std::error_code> ls_sync(
      const Path& path,
      const OpenContext& context = {}) const;

  using DirectoryTree::open;

  /// Builds @a path if unbuilt or dirty (or waits for a build under way) and
  /// returns its opened file once up to date, or the error of the failed build
  /// it waited on - or fails as the coordinator's `wait` does, for a request
  /// @a context says it cannot let wait.
  [[nodiscard]] OpenSender open(Path path,
                                const OpenContext& context = {}) const override;

  /// Starts building each output whose mode is `BuildMode::all` - its own
  /// `%build`, or else the tree's - that is not up to date, so it is in place
  /// before anyone opens it. From then on does the same for every such output
  /// declared later - by a changed manifest, or a file a pattern comes to match
  /// - or whose mode becomes that, and rebuilds any whose inputs change,
  /// whether or not it was ever opened. The outputs a generated manifest
  /// declares are not declared until it is built, so one whose `%build` holds
  /// it back holds them back too. A `tracing` or
  /// `status` output is left alone, as opening one is what brings it up to
  /// date. Returns once the builds are started, without waiting for them. Does
  /// nothing when called again.
  ///
  /// Call this once whatever serves the outputs to the commands that read
  /// them - the mount - is up, as their builds may open those outputs at once.
  void start() const;

  /// Whether @a path is an output built only when opened - its mode is
  /// `BuildMode::requested` - or lies in a directory output that is, whether or
  /// not it has been built. One that several rules claim is if they all say so.
  /// Builds nothing, and waits for nothing.
  [[nodiscard]] bool is_requested(const Path& path) const;

  /// What makebelieve is doing and what went wrong, as a `status` output
  /// holds it:
  /// - why the latest change to the manifest was rejected, one
  ///   `build.makebelieve:LINE: ...` problem per line;
  /// - each path claimed by more than one rule, as
  ///   `@/<path> is claimed by more than one rule:` followed by one indented
  ///   `build.makebelieve:LINE: <rule>` line per claim, in line order, ending
  ///   in ` (matching <source>)` for a pattern - its `@/` kept for an
  ///   output - and saying `it makes @/<directory> a file` for a rule that
  ///   would make one of the path's directories a file;
  /// - each build under way, as `@/<output> building: <command>`, or
  ///   `@/<output> waiting to build: <command>` while it waits its turn, with
  ///   ` (its last build failed)` after one whose last build did;
  /// - each output whose last build failed and is not building again, as
  ///   @link BuildFailureHandler describes it. One that read an output that
  ///   is failing still says so beside its own reason, as
  ///   `@/<output> failed (exit 1; it read @/<input>, which failed): ...` -
  ///   except that a copy of that output, which can only have failed for it,
  ///   gets the single line `@/<output> failed because @/<input> failed`.
  ///
  /// Each part is in path order. Empty once everything asked for is built and
  /// nothing is failing. Builds nothing. What a `status` output serves, for
  /// whatever wants it without reading one - tests, say.
  [[nodiscard]] std::string status_report() const;

  [[nodiscard]] Subscription subscribe_to_changes(
      const std::function<void(const DirectoryTreeDiff&)>& callback)
      const override;
};

/// @class BuildDirectoryTreeTestUtil
/// Test-only injection points for orderings of a `BuildDirectoryTree`'s
/// threads that otherwise come only by chance, so that what happens then can
/// be exercised deterministically. Not intended for production use.
class BuildDirectoryTreeTestUtil {
 public:
  /// Makes the next announcement of a change to `status` outputs, by any
  /// tree, call @a hook once it has noted the change and taken on announcing
  /// it, just before it writes them. One-shot: consumed by that announcement.
  static void before_next_status_write(std::function<void()> hook);

  /// Makes the next build to finish, of any tree, call @a hook just before
  /// its output is put in place, holding only the tree's layout lock - so a
  /// look at the output then sees it as it was. One-shot.
  static void before_next_publish(std::function<void()> hook);
};

}  // namespace makebelieve
