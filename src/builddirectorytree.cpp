// SPDX-License-Identifier: MIT
#include "builddirectorytree.hpp"

#include "buildcache.hpp"
#include "buildcoordinator.hpp"
#include "buildmode.hpp"
#include "buildpermits.hpp"
#include "dependencyindex.hpp"
#include "directorytreeutil.hpp"
#include "filesystemutil.hpp"
#include "inmemorydirectorytree.hpp"
#include "manifest.hpp"
#include "openedfileutil.hpp"
#include "path.hpp"
#include "pathmap.hpp"
#include "processinfo.hpp"
#include "scopeguard.hpp"
#include "shellrunner.hpp"
#include "tracer.hpp"

#include <boost_unordered.hpp>
#include <exec/static_thread_pool.hpp>
#include <stdexec/execution.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <filesystem>
#include <format>
#include <functional>
#include <iterator>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace makebelieve {

namespace {

// The default entry point.
constexpr std::string_view k_manifest_name = "build.makebelieve";

// The content an output holds before it has ever been built: a single null
// byte. Viewing a named char rather than a string literal keeps the length and
// the storage in step (a `string_view("", 1)` reads as out-of-bounds).
constexpr char k_null_byte = '\0';
constexpr std::string_view k_placeholder_content(&k_null_byte, 1);

// The most threads that read the disk at once as the cache is restored.
constexpr std::size_t k_restore_threads = 8;

// Calls @a each with every index below @a count, on several threads at once if
// there are enough to be worth it, and returns once all are done. What one
// throws is dropped, so whatever it was to work out is as it was.
template <class Each>
void for_each_index(std::size_t count, const Each& each) {
  std::atomic<std::size_t> next = 0;
  const auto work = [&]() noexcept {
    for (std::size_t i = next++; i < count; i = next++) {
      try {
        each(i);
      } catch (...) {  // NOLINT(bugprone-empty-catch)
      }
    }
  };
  constexpr std::size_t k_worth_a_thread = 16;
  const std::size_t threads =
      std::min({k_restore_threads, count / k_worth_a_thread,
                static_cast<std::size_t>(std::thread::hardware_concurrency())});
  std::vector<std::jthread> others;
  try {
    for (std::size_t i = 1; i < threads; ++i) {
      others.emplace_back(work);
    }
  } catch (const std::system_error&) {  // NOLINT(bugprone-empty-catch)
    // Done by as many as there are.
  }
  work();
}

// Creates every missing directory on the way to @a output's parent inside
// @a tree, so write_file()'s precondition that the parent exists holds even
// for a nested output like `@/out/foo.o`.
void ensure_parent_directories(InMemoryDirectoryTree& tree,
                               const Path& output) {
  std::vector<Path> missing;
  for (Path parent = output.parent(); !parent.empty();
       parent = parent.parent()) {
    if (tree.status_sync(parent).has_value()) {
      break;
    }
    missing.push_back(parent);
  }
  for (const Path& parent : std::views::reverse(missing)) {
    tree.make_directory(parent);
  }
}

// Removes @a output from @a tree along with any directories that removing it
// leaves empty, undoing ensure_parent_directories() - but for those in
// @a kept, which stay.
void remove_with_empty_parents(InMemoryDirectoryTree& tree,
                               const Path& output,
                               const std::set<Path>& kept) {
  if (!tree.status_sync(output).has_value()) {
    return;
  }
  tree.remove(output);
  for (Path directory = output.parent();
       !directory.empty() && !kept.contains(directory);
       directory = directory.parent()) {
    const auto children = tree.ls_sync(directory);
    if (!children.has_value() || !children->empty()) {
      return;
    }
    tree.remove(directory);
  }
}

constexpr std::string_view k_generated_prefix = "@/";

// A file a runner left, which the tree has taken over: deleted when this goes,
// unless something - the cache - takes it first.
class ScratchFile {
  std::filesystem::path m_path;

 public:
  ScratchFile() = default;
  explicit ScratchFile(std::filesystem::path path) : m_path(std::move(path)) {}
  ~ScratchFile() {
    if (!m_path.empty()) {
      std::error_code ignored;
      std::filesystem::remove(m_path, ignored);
    }
  }
  ScratchFile(ScratchFile&& other) noexcept
      : m_path(std::exchange(other.m_path, {})) {}
  ScratchFile& operator=(ScratchFile other) noexcept {
    std::swap(m_path, other.m_path);
    return *this;
  }
  ScratchFile(const ScratchFile&) = delete;

  [[nodiscard]] bool empty() const { return m_path.empty(); }

  // Hands the file over, so it is no longer deleted here.
  [[nodiscard]] std::filesystem::path release() {
    return std::exchange(m_path, {});
  }
};

// How close to being copied out of a directory output a file may have been
// written for a later write to keep its mtime, on a filesystem whose clock
// ticks coarsely - two seconds, on FAT. Within it, the next build compares
// what the file holds rather than trust its mtime and size.
constexpr std::chrono::seconds k_racy_window(2);

// How many builds of an output in a row may be abandoned because it changed
// while something waited on them. The next is let finish whatever happens,
// so an output that changes faster than it builds is still served.
constexpr unsigned k_max_abandoned_in_a_row = 3;

// How many builds of an output in a row may be followed by another, asked for
// by nobody, because each ended out of date; see Output::unsettled.
constexpr unsigned k_max_unsettled_in_a_row = 3;

// The error a wait on an abandoned build gets, which never leaves the tree:
// the waiter goes on to wait for the build that replaced it.
class SupersededCategory final : public std::error_category {
 public:
  [[nodiscard]] const char* name() const noexcept override {
    return "superseded";
  }
  [[nodiscard]] std::string message(int /*value*/) const override {
    return "build abandoned as its output changed";
  }
};

[[nodiscard]] std::error_code superseded() {
  static const SupersededCategory category;
  return {1, category};
}

// What BuildDirectoryTreeTestUtil::before_next_status_write() was last given,
// and not yet taken.
std::mutex g_status_write_hook_mutex;
std::function<void()> g_before_status_write;

// Takes the hook to call before the next status announcement writes, if any.
std::function<void()> take_before_status_write() {
  const std::lock_guard lock(g_status_write_hook_mutex);
  return std::exchange(g_before_status_write, nullptr);
}

// What BuildDirectoryTreeTestUtil::before_next_publish() was last given, and
// not yet taken.
std::function<void()> g_before_publish;

// Takes the hook to call before the next output is put in place, if any.
std::function<void()> take_before_publish() {
  const std::lock_guard lock(g_status_write_hook_mutex);
  return std::exchange(g_before_publish, nullptr);
}

// The tree whose layout lock this thread holds, if any. A subscriber told of
// a change to its outputs is told while that lock is held, so must not wait on
// it again - or on another tree's, which that tree's subscribers may hold
// while waiting on this one's.
thread_local const void* t_layout_holder = nullptr;

// The layout lock of @a tree, held - or, given `std::try_to_lock`, held only
// if it was free - noting that this thread holds it.
class LayoutLock {
  std::unique_lock<std::mutex> m_lock;
  const void* m_previous = nullptr;

 public:
  LayoutLock(std::mutex& mutex, const void* tree)
      : m_lock(mutex), m_previous(std::exchange(t_layout_holder, tree)) {}
  LayoutLock(std::mutex& mutex, const void* tree, std::try_to_lock_t)
      : m_lock(mutex, std::try_to_lock) {
    if (m_lock.owns_lock()) {
      m_previous = std::exchange(t_layout_holder, tree);
    }
  }
  ~LayoutLock() {
    if (m_lock.owns_lock()) {
      t_layout_holder = m_previous;
    }
  }

  [[nodiscard]] bool held() const { return m_lock.owns_lock(); }

  LayoutLock(const LayoutLock&) = delete;
  LayoutLock& operator=(const LayoutLock&) = delete;
  LayoutLock(LayoutLock&&) = delete;
  LayoutLock& operator=(LayoutLock&&) = delete;
};

const Path& output_root() {
  static const Path root = "@";
  return root;
}

// @a output as an input of the builds that read it, kept apart from source
// files by its `@/`.
Path as_input(const Path& output) {
  return output_root() / output;
}

// Whether @a error says there is nothing at a path: neither it nor, perhaps,
// a directory on the way to it.
bool is_missing(const std::error_code& error) {
  return error == std::errc::no_such_file_or_directory ||
         error == std::errc::not_a_directory;
}

// The content of a `tracing` output: the trace so far, or an empty one when
// nothing is being traced.
std::string trace_snapshot() {
  return g_tracer != nullptr ? g_tracer->snapshot() : std::string("[]\n");
}

// Appends @a output as a manifest names it, `@/` and all.
void append_output(std::string& report, const Path& output) {
  std::format_to(std::back_inserter(report), "@/{}", output);
}

// Appends @a command as its manifest line spells it after the `=`.
void append_command(std::string& report, const Command& command) {
  report += Manifest::action_name(command.action);
  if (!command.text.empty()) {
    report += ' ';
    report += command.text;
  }
}

// Appends @a text with each line indented, and every line ended by a newline
// alone. Blank lines at its end are left out, so they do not part one entry
// of a report from the next.
void append_indented(std::string& report, std::string_view text) {
  const std::size_t last = text.find_last_not_of("\r\n");
  text = last == std::string_view::npos ? std::string_view()
                                        : text.substr(0, last + 1);
  while (!text.empty()) {
    const std::size_t end = text.find('\n');
    std::string_view line = text.substr(0, end);
    text = end == std::string_view::npos ? std::string_view()
                                         : text.substr(end + 1);
    if (line.ends_with('\r')) {
      line.remove_suffix(1);
    }
    if (!line.empty()) {
      report += "    ";
      report += line;
    }
    report += '\n';
  }
}

// Appends why a build failed: its exit status if its command exited with one,
// otherwise the error itself.
void append_reason(std::string& report, const std::error_code& error) {
  if (error.category() == exit_status_category()) {
    report += "exit ";
    report += std::to_string(error.value());
  } else {
    report += error.message();
  }
}

// One rule's claim on a path, as a `status` output names it when more than one
// rule claims that path.
struct Claim {
  // What the rule would build. Its output is the claimed path, or a directory
  // of it - one the rule would make a file, where another rule needs a
  // directory.
  Command command;

  // The manifest file declaring the rule, its line there, and the rule as it
  // spells it.
  Path file;
  std::size_t line = 0;
  std::string rule;

  // The source file - or `@/` and the output - a pattern matched to claim
  // the path. Empty for a simple rule.
  Path matched;

  // When the rule says to build it, or nullopt for the mount's mode.
  std::optional<BuildMode> build;

  // Whether they claim the same thing, whenever they would build it.
  [[nodiscard]] friend bool operator==(const Claim& a, const Claim& b) {
    return std::tie(a.command, a.file, a.line, a.rule, a.matched) ==
           std::tie(b.command, b.file, b.line, b.rule, b.matched);
  }
};

// What a manifest's rules declare, given the files their patterns match.
struct Expansion {
  // An output as its rule declares it: the command that builds it, and when
  // to, or nullopt for the mount's mode. Apart, so that changing when an output
  // is built is no change to what it is built by.
  struct Declaration {
    Command command;
    std::optional<BuildMode> build;
  };

  // Each path exactly one rule claims, mapped to what that rule declares.
  std::map<Path, Declaration> declarations;

  // Each path more than one rule claims, mapped to every claim on it in line
  // order. Nothing builds it, and opening it fails.
  std::map<Path, std::vector<Claim>> conflicts;
};

// Calls @a visit with the path of each file beneath @a directory of
// @a source - only those directly in it unless @a recursive - relative to
// @a source's root. A directory that is missing or cannot be listed holds
// nothing.
void for_each_file(const DirectoryTree& source,
                   Path directory,
                   bool recursive,
                   std::invocable<const Path&> auto&& visit) {
  std::vector<Path> pending{std::move(directory)};
  while (!pending.empty()) {
    const Path listed = pending.back();
    pending.pop_back();
    const auto entries = DirectoryTreeUtil::ls(source, listed);
    if (!entries.has_value()) {
      continue;
    }
    for (const TreeEntry& entry : *entries) {
      if (std::holds_alternative<FileInfo>(entry.info)) {
        visit(entry.path);
      } else if (recursive) {
        pending.push_back(entry.path);
      }
    }
  }
}

// The directories whose entries decide which files some patterns match, by
// key: each that a pattern matches in, mapped to whether the pattern lists
// every directory beneath it too, and each on the way to one, mapped to false,
// since any of them coming or going changes what is in it.
class PatternDirectories {
  PathMap<bool> m_directories;

 public:
  // Adds the directory a pattern matches in, listing every directory beneath
  // it if @a recursive.
  void add(const Path& directory, bool recursive) {
    Path key = FileSystemUtil::path_key(directory);
    bool& lists_beneath = m_directories[key];
    lists_beneath = lists_beneath || recursive;
    // Each directory held has its ancestors held already.
    while (!key.empty()) {
      key = key.parent();
      if (m_directories.contains(key)) {
        break;
      }
      m_directories[key] = false;
    }
  }

  // Whether @a diff changes the entries of one of these directories, or of
  // any directory beneath one a pattern lists recursively, or one of them
  // coming or going, alone or beneath something that did.
  [[nodiscard]] bool changed_by(const DirectoryTreeDiff& diff) const {
    const auto key = [](const Path& path) {
      return FileSystemUtil::path_key(path);
    };
    const auto beneath_recursive = [&](const Path& at) {
      return std::ranges::any_of(
          m_directories.ancestors(at),
          [](const auto& entry) { return entry.second; });
    };
    return std::ranges::any_of(diff.changed_listings,
                               [&](const Path& path) {
                                 const Path k = key(path);
                                 return m_directories.contains(k) ||
                                        beneath_recursive(k);
                               }) ||
           std::ranges::any_of(diff.changed_subtrees, [&](const Path& path) {
             const Path k = key(path);
             return !m_directories.subtree(k).empty() || beneath_recursive(k);
           });
  }
};

// What reading a manifest and every file it imports found: their rules, or
// why - one problem per line - they could not be read or have lines that
// cannot be accepted; and, either way, what a change to would change them.
struct LoadedManifest {
  std::expected<std::vector<Manifest::Rule>, std::string> rules;

  // Every manifest file read, or looked for and missing.
  std::vector<Path> files;

  // The directories whose entries decide which files a pattern import
  // matches.
  PatternDirectories directories;

  // Each import of an output - a generated manifest - with the directory of
  // outputs it gives that manifest, whose lookups wait for it.
  struct Generated {
    Path prefix;
    Path output;
  };
  std::vector<Generated> generated;

  // The text of each generated manifest whose rules were taken: the one just
  // built, or the last good one.
  std::unordered_map<Path, std::string> generated_texts;

  // Why a generated manifest's latest text was passed over for its last good
  // one, or for nothing, one problem per line - which, unlike a problem
  // anywhere else, rejects only that manifest.
  std::string generated_problems;
};

// The text of the generated manifest @a output as built, if it is up to date
// and built without failing.
using GeneratedReader = std::function<std::optional<std::string>(const Path&)>;

// Reads the manifest in @a source and, as its imports say, the files it
// imports, and theirs - a generated manifest's text as @a read_generated
// gives it, or else as @a last_good last had it. No manifest at all means no
// rules.
LoadedManifest load_manifest(
    const DirectoryTree& source,
    const GeneratedReader& read_generated = {},
    const std::unordered_map<Path, std::string>& last_good = {}) {
  LoadedManifest loaded;
  std::vector<Manifest::Rule> rules;
  std::vector<std::string> problems;
  // How many problems were reported, each one seen before too.
  std::size_t reported = 0;
  const auto problem = [&](std::string text) {
    ++reported;
    if (!std::ranges::contains(problems, text)) {
      problems.push_back(std::move(text));
    }
  };
  std::vector<std::string> generated_problems;

  // Reads @a file - or takes @a given as its text - imported as @a context
  // says through @a chain - each file importing the next, @a file last - and
  // loads what it imports in turn. Returns the variables it used, or nullopt
  // if it could not be read.
  // @a file is a copy, as the first is an element of @a chain, which grows.
  // NOLINTNEXTLINE(misc-no-recursion): as deep as imports go, which end
  const auto load = [&](const auto& self, Path file,
                        const Manifest::Context& context,
                        std::vector<Path>& chain, const std::string* given)
      -> std::optional<std::set<std::string, std::less<>>> {
    std::expected<std::string, std::error_code> text;
    if (given != nullptr) {
      text = *given;
    } else {
      loaded.files.push_back(file);
      text = DirectoryTreeUtil::wait_read(
          DirectoryTreeUtil::read_whole(source, file));
    }
    if (!text.has_value()) {
      if (chain.size() == 1 &&
          text.error() == std::errc::no_such_file_or_directory) {
        return std::set<std::string, std::less<>>();
      }
      problem(std::format("{}: {}", file, text.error().message()));
      return std::nullopt;
    }

    const Manifest parsed = Manifest::parse(*text, context);
    for (const Manifest::Error& error : parsed.errors()) {
      problem(std::format("{}:{}: {}", file, error.line, error.message));
    }
    for (const Manifest::Rule& rule : parsed.rules()) {
      Manifest::Rule& kept = rules.emplace_back(rule);
      kept.file = file;
    }

    for (const Manifest::Import& import : parsed.imports()) {
      std::vector<Manifest::Import> imports;
      if (!import.is_pattern()) {
        imports.push_back(import);
      } else {
        loaded.directories.add(import.pattern->directory,
                               import.pattern->recursive);
        for_each_file(
            source, import.pattern->directory, import.pattern->recursive,
            [&](const Path& path) {
              if (std::optional<Manifest::Import> matched =
                      Manifest::instantiate(import, std::format("{}", path))) {
                imports.push_back(std::move(*matched));
              }
            });
      }
      for (const Manifest::Import& one : imports) {
        if (std::ranges::any_of(chain, [&](const Path& in) {
              return FileSystemUtil::path_key(in) ==
                     FileSystemUtil::path_key(one.path);
            })) {
          problem(
              std::format("{}:{}: `{}` imports `{}`, which imports it in "
                          "turn, so its outputs would never end",
                          file, one.line, one.text, one.path));
          continue;
        }
        Manifest::Context imported{
            .prefix = one.prefix,
            .directory = one.directory.value_or(one.path.parent()),
            .variables = {},
            .rules = one.rules};
        for (const auto& [variable, set] : one.variables) {
          imported.variables.emplace(variable, set.value);
        }
        chain.push_back(one.path);
        std::optional<std::set<std::string, std::less<>>> used;
        if (one.path == output_root() || !one.path.is_within(output_root())) {
          used = self(self, one.path, imported, chain, nullptr);
        } else {
          // Its text as just built, else as last loaded - each taken only if
          // it, and everything it imports, loads without a problem, which
          // is otherwise reported as one of its own.
          const Path output = one.path.relative_to(output_root());
          loaded.generated.push_back(LoadedManifest::Generated{
              .prefix = one.prefix, .output = output});
          std::vector<std::string> candidates;
          if (read_generated) {
            if (std::optional<std::string> built = read_generated(output)) {
              candidates.push_back(std::move(*built));
            }
          }
          if (const auto last = last_good.find(output);
              last != last_good.end() &&
              (candidates.empty() || candidates.front() != last->second)) {
            candidates.push_back(last->second);
          }
          for (const std::string& candidate : candidates) {
            const std::size_t problems_before = problems.size();
            const std::size_t reported_before = reported;
            const std::size_t rules_before = rules.size();
            const std::size_t generated_before = loaded.generated.size();
            used = self(self, one.path, imported, chain, &candidate);
            if (reported == reported_before) {
              loaded.generated_texts.insert_or_assign(output, candidate);
              break;
            }
            used.reset();
            for (std::string& failure : std::ranges::subrange(
                     problems.begin() +
                         static_cast<std::ptrdiff_t>(problems_before),
                     problems.end())) {
              if (!std::ranges::contains(generated_problems, failure)) {
                generated_problems.push_back(std::move(failure));
              }
            }
            problems.resize(problems_before);
            reported = reported_before;
            rules.erase(
                rules.begin() + static_cast<std::ptrdiff_t>(rules_before),
                rules.end());
            loaded.generated.resize(generated_before);
          }
        }
        chain.pop_back();
        if (!used.has_value()) {
          continue;
        }
        for (const auto& [variable, set] : one.variables) {
          if (!set.captured && !used->contains(variable)) {
            problem(std::format("{}:{}: `{}` sets `${}`, which `{}` never uses",
                                file, set.line, one.text, variable, one.path));
          }
        }
      }
    }
    return parsed.used_variables();
  };

  std::vector<Path> chain = {k_manifest_name};
  load(load, chain.front(), Manifest::Context{}, chain, nullptr);
  for (const std::string& text : generated_problems) {
    if (!loaded.generated_problems.empty()) {
      loaded.generated_problems += '\n';
    }
    loaded.generated_problems += text;
  }

  std::vector<Path> generated;
  generated.reserve(loaded.generated.size());
  for (const LoadedManifest::Generated& one : loaded.generated) {
    generated.push_back(one.prefix);
  }
  for (const Manifest::Error& error : Manifest::link(rules, generated)) {
    problem(std::format("{}:{}: {}", error.file, error.line, error.message));
  }
  if (problems.empty()) {
    loaded.rules = std::move(rules);
  } else {
    std::string joined;
    for (const std::string& text : problems) {
      if (!joined.empty()) {
        joined += '\n';
      }
      joined += text;
    }
    loaded.rules = std::unexpected(std::move(joined));
  }
  return loaded;
}

// Finds every path @a rules claim, a pattern rule claiming one for every file
// in @a source its pattern matches right now and every output it matches.
// Two rules may claim the same path, or one may claim a path as a file where
// another claims something inside it: each such path is a conflict, and every
// other path's one claim declares it.
Expansion expand_rules(const DirectoryTree& source,
                       const std::vector<Manifest::Rule>& rules) {
  std::unordered_map<Path, std::vector<Claim>> claims;
  const auto claim = [&](const Manifest::Rule& rule,
                         const Manifest::Rule& simple, Path matched) {
    claims[simple.output].push_back(
        Claim{.command = Command{.output = simple.output,
                                 .action = simple.action,
                                 .text = simple.command,
                                 .directory = simple.directory,
                                 .directory_output = simple.directory_output},
              .file = rule.file,
              .line = rule.line,
              .rule = rule.text,
              .matched = std::move(matched),
              .build = rule.build});
  };
  for (const Manifest::Rule& rule : rules) {
    if (!rule.is_pattern()) {
      claim(rule, rule, {});
      continue;
    }
    if (rule.pattern->over_outputs) {
      continue;  // below, once there are outputs to match
    }
    for_each_file(
        source, rule.pattern->directory, rule.pattern->recursive,
        [&](const Path& path) {
          if (const std::optional<Manifest::Rule> matched =
                  Manifest::instantiate(rule, std::format("{}", path))) {
            claim(rule, *matched, path);
          }
        });
  }

  // A pattern over outputs matches every path claimed so far, which may be
  // what lets another match, so go round until nothing is added - matching
  // each path once per rule. The manifest rejects patterns that could feed
  // themselves, so this ends.
  std::set<std::pair<std::size_t, Path>> tried;
  for (bool added = true; added;) {
    added = false;
    for (std::size_t index = 0; index < rules.size(); ++index) {
      const Manifest::Rule& rule = rules[index];
      if (!rule.is_pattern() || !rule.pattern->over_outputs) {
        continue;
      }
      std::vector<std::pair<Manifest::Rule, Path>> matches;
      for (const auto& [output, others] : claims) {
        if (!tried.emplace(index, output).second) {
          continue;
        }
        // A directory output's contents are not known until it is built,
        // and it is no file to match itself.
        if (std::ranges::any_of(others, [](const Claim& other) {
              return other.command.directory_output;
            })) {
          continue;
        }
        if (std::optional<Manifest::Rule> matched =
                Manifest::instantiate(rule, std::format("{}", output))) {
          matches.emplace_back(std::move(*matched), output);
        }
      }
      for (const auto& [matched, output] : matches) {
        claim(rule, matched, as_input(output));
        added = true;
      }
    }
  }

  // A path claimed with something claimed inside it is a directory, and each
  // claim on it, which would make it a file, conflicts with every claim
  // inside it.
  std::unordered_set<Path> directories;
  for (const auto& [output, others] : claims) {
    for (Path parent = output.parent(); !parent.empty();
         parent = parent.parent()) {
      if (claims.contains(parent)) {
        directories.insert(parent);
      }
    }
  }

  Expansion expansion;
  for (const auto& [output, own] : claims) {
    if (directories.contains(output)) {
      continue;
    }
    std::vector<Claim> all = own;
    for (Path parent = output.parent(); !parent.empty();
         parent = parent.parent()) {
      if (directories.contains(parent)) {
        const std::vector<Claim>& above = claims.at(parent);
        all.insert(all.end(), above.begin(), above.end());
      }
    }
    if (all.size() == 1) {
      expansion.declarations.emplace(
          output,
          Expansion::Declaration{.command = std::move(all.front().command),
                                 .build = all.front().build});
      continue;
    }
    std::ranges::sort(all, [](const Claim& a, const Claim& b) {
      return std::tie(a.file, a.line, a.matched, a.command.output) <
             std::tie(b.file, b.line, b.matched, b.command.output);
    });
    expansion.conflicts.emplace(output, std::move(all));
  }
  return expansion;
}

}  // namespace

class BuildDirectoryTree::Impl {
  // Used when the tree is given no coordinator: no limit on builds, and no
  // request found to come from any.
  std::optional<exec::static_thread_pool> m_own_workers;
  std::optional<BuildCoordinator> m_own_coordinator;

  // The directory structure and file contents we present. Each declared output
  // starts as a placeholder, replaced by real content once its command
  // succeeds - but for a `status` output, which holds its report from the
  // start. Only placeholders and reports, and what a runner gave as bytes,
  // are held in memory: everything else is served from the file it was built
  // into, or restored from, kept open.
  InMemoryDirectoryTree m_structure;

  // The manifest's home, observed for input and manifest changes.
  const DirectoryTree& m_source;

  // Serialises every write to m_structure (placeholders, removals, build
  // results) with the change to m_outputs behind it, so a build that finishes
  // just as its rule is removed cannot write the output back. Taken before
  // m_mutex, and held while m_structure notifies subscribers, so a subscriber
  // must not open() through us from its callback.
  std::mutex m_layout_mutex;

  // Guards all the build bookkeeping below, which reads (on filesystem threads)
  // and source-change notifications (on the source's watcher thread) race over.
  // Never held across a call to the runner or m_structure, so a synchronous
  // runner or a subscriber reading back through us cannot deadlock on it.
  std::mutex m_mutex;

  // The rules of the manifest as last accepted, and every directory whose list
  // of children decides which files their patterns match. Touched only by the
  // constructor and the source-change callback, so unguarded.
  std::vector<Manifest::Rule> m_rules;
  PatternDirectories m_pattern_directories;

  // Every manifest file the manifest was last read from, or looked for, and
  // the directories deciding which files its pattern imports match, as
  // load_manifest() found them: a change to any is a change to the manifest.
  // Touched only as m_rules is.
  std::vector<Path> m_manifest_files;
  PatternDirectories m_import_directories;

  // Every path more than one rule claims right now, as expand_rules() found
  // it: not in m_outputs, never built, shown with its placeholder, and
  // failing whatever opens it.
  std::map<Path, std::vector<Claim>> m_conflicts;

  // Held by each wait on a build; see ActiveBuild::waiters.
  struct Waiting {};

  struct ActiveBuild {
    // The command as it was when claimed, even if its rule changes mid-build.
    Command command;

    // The build as the coordinator knows it, and the one to follow it, created
    // by an open that arrived after the output changed mid-build and started
    // once this one ends.
    BuildCoordinator::AttemptPtr attempt;
    BuildCoordinator::AttemptPtr next;

    // The moment this was claimed, so a change at it or after may have landed
    // once the command had read what it changed.
    std::uint64_t began = 0;

    // The output's generation when this started, so its result is kept in the
    // cache only if nothing invalidated it since.
    std::uint64_t generation = 0;

    // Shared with every wait on this build or the next, and handed on to the
    // next, so something waits while anything else holds it.
    std::shared_ptr<const Waiting> waiters;

    // Whether this was stopped because its output changed while something
    // waited on it, or on `next`: whatever it gives is thrown away and the next
    // build started, which those waiting go on to wait for.
    bool abandoned = false;

    // How many builds in a row have been abandoned, up to
    // k_max_abandoned_in_a_row.
    unsigned abandoned_in_a_row = 0;

    // Set when the coordinator starts the command.
    bool running = false;

    // How it looked at an output, and the moment it first did: a change before
    // that is one it saw.
    struct Read {
      bool listed = false;
      std::uint64_t since = 0;
    };

    // Outputs opened, looked up or listed through us. Tracing sees only the
    // source.
    std::unordered_map<Path, Read> reads;

    // Outputs it looked up while they were out of date that have been built
    // since, and that it has not opened since looking. Any left once it is done
    // leaves what it built out of date.
    std::unordered_set<Path> saw_replaced;
  };

  // Builds from claim to completion, in path order for status reports. An
  // output both active and stale changed after its build was claimed. Apart
  // from m_outputs, as a build outlives its output's rule.
  std::map<Path, ActiveBuild> m_active_builds;

  // The build of each generated manifest that has finished, but whose rules are
  // not in place yet, which a lookup waits for as if it were still under way.
  std::unordered_map<Path, BuildCoordinator::AttemptPtr> m_applying;

  // When outputs with no `%build` of their own are built, though
  // BuildMode::all acts as BuildMode::predicted until m_started; see mode_of()
  // and is_always_built().
  const BuildMode m_mode;

  // Whether start() has been called.
  bool m_started = false;

  // How long a build of a BuildMode::predicted output that nobody waited on may
  // go unread before that output stops being rebuilt unasked.
  const std::chrono::steady_clock::duration m_unread_timeout;

  // The id of the last build started, which ties the arrow drawn from the open
  // that asked for it to the build itself.
  std::uint64_t m_last_build_id = 0;

  // The rows builds are recorded on, one per build running at once.
  TraceLanePool m_build_lanes{"build"};

  // The inputs each output's last build read, matched against a change to find
  // what to rebuild.
  DependencyIndex m_dependencies;

  // Counts each build claimed and each output a build looks at, to tell which
  // of those a change came after.
  std::uint64_t m_moment = 0;

  // What has changed while builds run, by the moment it did, as what a build
  // reads is in m_dependencies only once it ends: changed_since() then matches
  // it against these. Kept only while a build claimed no later is under way.
  std::map<std::uint64_t, DirectoryTreeDiff> m_recent_changes;

  // Where builds are kept across runs; may be null.
  BuildCache* m_cache;

  // Taken around each change to m_cache, before m_mutex, so a build's record
  // is stored only if nothing invalidated the build first, and an
  // invalidation's dropping of records always comes after any such store.
  std::mutex m_cache_mutex;

  CommandRunner m_runner;

  // Runs every build and holds every open that waits on one.
  BuildCoordinator* m_coordinator;

  // Told why a changed manifest was rejected; may be empty.
  ManifestErrorHandler m_on_manifest_error;

  // Told of each build that failed; may be empty.
  BuildFailureHandler m_on_build_failure;

  // Every declared `status` output, kept in step with m_outputs.
  std::vector<Path> m_status_outputs;

  // Every declared directory output, kept in step with m_outputs, as every
  // lookup asks whether it lies in one.
  boost::unordered_flat_set<Path> m_directory_outputs;

  // Whether what a `status` output shows may have changed since the `status`
  // outputs were last written.
  bool m_status_behind = false;

  // Whether a change was announced, by writing it, since a `status` output was
  // last read: until it is read again, further changes are not.
  bool m_status_announced = false;

  // Subscribers, as subscribe_to_changes() was given them: told by the tree
  // itself of each change to its `status` outputs, once it holds no lock, so
  // that they may read back whatever they like - any tree's `status` outputs
  // included - rather than by m_structure, which tells them with the layout
  // lock held.
  std::mutex m_subscribers_mutex;
  std::list<std::function<void(const DirectoryTreeDiff&)>> m_subscribers;

  // Why the latest change to the manifest was rejected, one problem per line,
  // or empty if it was accepted.
  std::string m_manifest_problems;

  // The text of each generated manifest whose rules are in use, which a later
  // load falls back on if what it is built as next cannot be. Touched only
  // with the gate held.
  std::unordered_map<Path, std::string> m_generated_texts;

  // Every output imported as a manifest, mapped to the directories of outputs
  // it fills, which looks in wait for it. Guarded by m_mutex.
  std::map<Path, std::set<Path>> m_generated;

  // Those of the directories in m_generated that are kept in m_structure
  // whether or not anything is in them, so whatever walks the tree finds them
  // before the manifests that fill them are built. Guarded by m_mutex.
  std::set<Path> m_generated_directories;

  // One file of a directory output as its last build left it: when the
  // command last wrote it, and its size, as it was in the directory the
  // command wrote - which tell whether a later build left it alone - and the
  // copy of it that is served, with the size and mtime it is served with.
  struct SnapshotFile {
    std::filesystem::file_time_type written;
    std::uintmax_t written_size = 0;
    std::shared_ptr<const OpenedFile> file;
    FileInfo served;

    // The hash of its content, worked out only while there is a cache.
    std::string hash;

    // Whether it was written so close to when it was copied that a later
    // write might keep its mtime - as a filesystem's clock ticks coarsely -
    // so the next build compares its content rather than trust its stamp.
    bool racy = false;
  };

  // What a directory output's last build left in it: each file, and each
  // directory, by its path within the output - and when it was taken, which
  // is when each file it copied is served as written.
  struct Snapshot {
    std::unordered_map<Path, SnapshotFile> files;
    std::set<Path> directories;
    std::chrono::file_clock::time_point taken;
  };

  // Why an output's last build failed: how its command went wrong, and an
  // output it read that had failed, if one did - which for a copy of that
  // output is the reason enough, but for a command may not be, as it may have
  // dealt with that and failed for another reason.
  struct Failure {
    std::error_code error;
    std::string standard_error;
    std::optional<Path> failed_input;

    // With BuildMode::once, whether neither its inputs nor its rule have
    // changed since that build started, so an open fails as it did rather than
    // building again. Cleared by invalidate(), which every such change goes
    // through.
    bool stands = false;
  };

  // An output whose builds keep ending out of date; see Output::unsettled.
  struct Unsettled {
    // How many have, in a row.
    unsigned builds = 0;

    // Whether the build failure handler was told it is no longer rebuilt.
    bool told = false;
  };

  // A declared output, from when its rule appears until it goes. One whose rule
  // changes is the same output, unless it was a file and is now a directory, or
  // the other way about.
  struct Output {
    // What (re)builds it, following the manifest and the files its patterns
    // match as they change.
    Command command;

    // When its rule says to build it, or nullopt for m_mode; see mode_of().
    std::optional<BuildMode> build;

    // Whether it needs (re)building: every output but a `status` output, which
    // nobody builds, starts stale; a successful build clears it, an input
    // change marks it stale again.
    bool stale = false;

    // Whether it has been opened, so that an input change rebuilds it unasked
    // if its mode is BuildMode::predicted, for one; see rebuilds_unasked().
    bool opened = false;

    // Whether it is built, and rebuilt, whether or not it was ever opened, as
    // is_always_built() last gave it.
    bool always_built = false;

    // Whether `snapshot` is served, rather than only what the next build is
    // compared against: what an earlier run left, whose record no longer held.
    bool serves_snapshot = false;

    // m_last_generation when it was declared or last went stale through
    // invalidate(): a build started at one describes it only while that stands.
    std::uint64_t generation = 0;

    // Set once a change is found, only as a build ends, to have put it out of
    // date - or an output it reads was put out of date while this was set for
    // that - until a build ends still up to date. A command that writes what
    // it reads never settles, so past k_max_unsettled_in_a_row this is no
    // longer rebuilt as such a build ends, but only once opened or something
    // else changes.
    std::optional<Unsettled> unsettled;

    // When it was first built, since it was last opened, by a build nobody
    // waited on while its mode was BuildMode::predicted: the start of the time
    // it has to be read in to go on being rebuilt unasked. Opening it clears
    // it.
    std::optional<std::chrono::steady_clock::time_point> unread_since;

    // The hash of its content as served, kept while there is a cache, so a
    // build that reads it can record what it read; otherwise empty. A `tracing`
    // or `status` output has none, so what reads one is not kept: the next run
    // would have nothing to check it against. Nor has a directory output, whose
    // files each have their own.
    std::string hash;

    // Set if its last build failed, until one succeeds.
    std::optional<Failure> failure;

    // For a directory output, what its last build left in it.
    std::optional<Snapshot> snapshot;

    // The builds under way, or finished since, that looked it up through the
    // mount while it was unbuilt, out of date or building: they saw what it was
    // before, and so go out of date once it is built - or, if still under way
    // then, once they end, through ActiveBuild::saw_replaced. A build that goes
    // on to open it waits for it to be up to date, and so is dropped.
    std::unordered_set<Path> saw_out_of_date;

    // For a directory output, what it serves, or null before it is built.
    [[nodiscard]] const Snapshot* served() const {
      return serves_snapshot && snapshot.has_value() ? &*snapshot : nullptr;
    }
  };

  // Every declared output, in path order for status reports.
  std::map<Path, Output> m_outputs;

  // The last Output::generation given out. Shared by every output, so one
  // removed and declared again never repeats one.
  std::uint64_t m_last_generation = 0;

  // Whether the manifest is to be reloaded once the work under way with the
  // gate held is done: a generated manifest was built during it, on the same
  // thread. Touched only with the gate held.
  bool m_reload_pending = false;

  // Every build under way. Destruction requests a stop through it, telling
  // those builds their results are no longer wanted, then joins it, so none
  // completes into a tree that is gone.
  stdexec::counting_scope m_builds;

  // Drains the source-change callback on teardown: the callback holds the gate
  // while it touches our state and bails if closed, and the destructor closes
  // it (waiting out any callback in progress) before destroying that state. A
  // shared_ptr so the callback can lock it safely even after we are gone.
  // Recursive, as a build finishing inline within that work comes back to it.
  struct Gate {
    std::recursive_mutex mutex;
    bool open = true;

    // Whether work is under way with the gate held - so, to whoever has just
    // locked it, whether that work is further up its own stack.
    bool busy = false;

    // Marks the gate busy for as long as what it returns lives.
    // @pre The gate is held, and not busy.
    [[nodiscard]] auto work() {
      busy = true;
      return ScopeGuard([this] { busy = false; });
    }
  };
  std::shared_ptr<Gate> m_gate = std::make_shared<Gate>();

  // Observes the source for input changes for as long as this tree lives.
  std::optional<Subscription> m_source_subscription;

 public:
  Impl(const DirectoryTree& source,
       CommandRunner runner,
       BuildCoordinator* coordinator,
       ManifestErrorHandler on_manifest_error,
       BuildCache* cache,
       BuildFailureHandler on_build_failure,
       BuildMode mode,
       std::chrono::steady_clock::duration unread_timeout)
      : m_source(source),
        m_mode(mode),
        m_unread_timeout(unread_timeout),
        m_cache(cache),
        m_runner(std::move(runner)),
        m_coordinator(coordinator),
        m_on_manifest_error(std::move(on_manifest_error)),
        m_on_build_failure(std::move(on_build_failure)) {
    if (m_coordinator == nullptr) {
      m_coordinator = &m_own_coordinator.emplace(
          unlimited_permits(), BuildProcessTracker::none(),
          m_own_workers.emplace(1).get_scheduler());
    }
    // Only at the start: one removed later is no more than an edit to it.
    if (const auto manifest =
            DirectoryTreeUtil::status(m_source, k_manifest_name);
        !manifest.has_value() &&
        manifest.error() == std::errc::no_such_file_or_directory) {
      throw std::runtime_error(std::format(
          "no {0} in the source directory, so there is nothing to serve; "
          "create {0} there, or run makebelieve from the directory that has "
          "one",
          k_manifest_name));
    }
    // Nothing is built yet, so no generated manifest has rules.
    const std::lock_guard gate_lock(m_gate->mutex);
    const ScopeGuard working = m_gate->work();
    LoadedManifest loaded = load_manifest(m_source);
    if (!loaded.rules.has_value()) {
      throw std::runtime_error(loaded.rules.error());
    }
    accept_manifest(std::move(loaded));

    // Subscribe only once the outputs are in place, so the callback cannot race
    // the constructor. Restoring from the cache holds the callback off
    // meanwhile, so a change that lands while stamps are compared is applied
    // after - never lost between a stamp and the subscription.
    m_source_subscription = source.subscribe_to_changes(
        [this, gate = m_gate](const DirectoryTreeDiff& diff) {
          const std::lock_guard lock(gate->mutex);
          if (gate->open) {
            const ScopeGuard working = gate->work();
            on_source_change(diff);
            run_pending_reloads();
          }
        });
    if (m_cache != nullptr) {
      // Best-effort: whatever it restored before failing is consistent, and
      // the rest builds afresh. Never thrown out of here, where a callback
      // may already be waiting on the gate to run against this object.
      try {
        // A generated manifest restored brings rules whose outputs may be
        // restored in turn - and so on, each manifest once.
        std::unordered_set<Path> imported;
        RestoreReads reads;
        reads.records = m_cache->records();
        restore_from_cache(reads, false);
        while (restored_generated(imported)) {
          reload_manifest();
          restore_from_cache(reads, false);
        }
        restore_from_cache(reads, true);
      } catch (...) {  // NOLINT(bugprone-empty-catch)
      }
    }
    run_pending_reloads();
  }

  ~Impl() {
    // Close the gate first, so no source notification runs against the state we
    // are about to destroy; then stop observing, cancel the builds under way
    // and wait for each to complete.
    {
      const std::lock_guard lock(m_gate->mutex);
      m_gate->open = false;
    }
    m_source_subscription.reset();
    m_builds.request_stop();
    stdexec::sync_wait(m_builds.join());
  }

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  [[nodiscard]] std::expected<EntryInfo, std::error_code> status_sync(
      const Path& path,
      const OpenContext& context) {
    record_look(path, context, false);
    return m_structure.status_sync(path);
  }

  [[nodiscard]] std::expected<std::vector<TreeEntry>, std::error_code> ls_sync(
      const Path& path,
      const OpenContext& context) {
    record_look(path, context, true);
    return m_structure.ls_sync(path);
  }

  bool needs_lookup(const Path& prefix, const OpenContext& context) {
    if (context.requester_pid == 0) {
      return false;
    }
    // A held lookup may become a hit. A build also depends on its misses.
    {
      const std::lock_guard lock(m_mutex);
      if (directory_output_of(prefix).has_value() ||
          std::ranges::any_of(m_generated, [&prefix](const auto& generated) {
            return std::ranges::any_of(generated.second,
                                       [&prefix](const Path& directory) {
                                         return prefix.is_within(directory);
                                       });
          })) {
        return true;
      }
    }
    return m_coordinator->resolve(context.requester_pid).has_value();
  }

  // status_sync() once every output that holds a look at @a path, as
  // held_outputs() gives them, is up to date - at once for nobody's look.
  [[nodiscard]] StatusSender status(const Path& path,
                                    const OpenContext& context) {
    if (context.requester_pid == 0 || held_outputs(path, false).empty()) {
      return stdexec::just() | stdexec::then([this, path, context] {
               return status_sync(path, context);
             });
    }
    // Inline, as for open(): its continuations run wherever the coordinator
    // completes them.
    return stdexec::write_env(status_after(path, context),
                              stdexec::prop{stdexec::get_start_scheduler,
                                            stdexec::inline_scheduler{}});
  }

  // As status(), for ls_sync().
  [[nodiscard]] ListSender ls(const Path& path, const OpenContext& context) {
    if (context.requester_pid == 0 || held_outputs(path, true).empty()) {
      return stdexec::just() | stdexec::then([this, path, context] {
               return ls_sync(path, context);
             });
    }
    return stdexec::write_env(ls_after(path, context),
                              stdexec::prop{stdexec::get_start_scheduler,
                                            stdexec::inline_scheduler{}});
  }

  exec::task<std::expected<EntryInfo, std::error_code>> status_after(
      Path path,
      OpenContext context) {
    if (const std::expected<void, std::error_code> held =
            co_await wait_for_holds(path, false, context);
        !held.has_value()) {
      co_return std::unexpected(held.error());
    }
    co_return status_sync(path, context);
  }

  exec::task<std::expected<std::vector<TreeEntry>, std::error_code>> ls_after(
      Path path,
      OpenContext context) {
    if (const std::expected<void, std::error_code> held =
            co_await wait_for_holds(path, true, context);
        !held.has_value()) {
      co_return std::unexpected(held.error());
    }
    co_return ls_sync(path, context);
  }

  // Records, against the build whose command @a context says asked, that it
  // looked up - or, if @a listed, listed - @a path through the mount. A
  // request from anything else, such as a command outside any build,
  // records nothing.
  void record_look(const Path& output,
                   const OpenContext& context,
                   bool listed) {
    if (context.requester_pid == 0) {
      return;
    }
    {
      // Nothing to resolve while no build is under way.
      const std::lock_guard lock(m_mutex);
      if (m_active_builds.empty()) {
        return;
      }
    }
    // Unlocked: it may read /proc.
    const std::optional<Path> reader =
        m_coordinator->resolve(context.requester_pid);
    if (!reader.has_value()) {
      return;
    }
    const std::lock_guard lock(m_mutex);
    const auto active = m_active_builds.find(*reader);
    if (active == m_active_builds.end()) {
      return;
    }
    ActiveBuild::Read& read = note_read(active->second, output);
    read.listed = read.listed || listed;
    // What it saw of an output that is not yet what it will be.
    if (output == *reader) {
      return;
    }
    if (Output* const seen = find_output(output);
        seen != nullptr && (seen->stale || m_active_builds.contains(output))) {
      seen->saw_out_of_date.insert(*reader);
    }
  }

  // What a `status` output holds: the manifest's problems, then each build
  // under way, then each output whose last build failed and is not building
  // again, each in path order.
  [[nodiscard]] std::string status_report() {
    const std::lock_guard lock(m_mutex);
    return status_report_locked();
  }

  // As status_report(). @pre m_mutex is held.
  [[nodiscard]] std::string status_report_locked() const {
    std::string report;
    if (!m_manifest_problems.empty()) {
      report += m_manifest_problems;
      report += '\n';
    }
    for (const auto& [output, claims] : m_conflicts) {
      append_conflict(report, output, claims);
    }
    for (const auto& [output, build] : m_active_builds) {
      // One whose rule went, or became a report's, mid-build is no longer the
      // report's concern.
      const Output* const declared = find_output(output);
      if (Manifest::is_report(build.command.action) || declared == nullptr ||
          Manifest::is_report(declared->command.action)) {
        continue;
      }
      append_output(report, output);
      report += build.running ? " building: " : " waiting to build: ";
      append_command(report, build.command);
      if (declared->failure.has_value()) {
        report += " (its last build failed)";
      }
      report += '\n';
    }
    for (const auto& [output, declared] : m_outputs) {
      if (const std::optional<Failure>& failure = declared.failure;
          failure.has_value() && !m_active_builds.contains(output)) {
        append_failure(report, output, declared.command, *failure,
                       failure->failed_input.has_value() &&
                           is_failing(*failure->failed_input));
      }
    }
    return report;
  }

  // Waits, through the coordinator, for the build of a declared output that
  // brings it up to date - joining the one under way unless the output has
  // changed since it started, otherwise the next, which is started here if the
  // output is idle - and returns that build's error, if it failed. An open by
  // one of our builds' commands is recorded as that build's read, waiting or
  // not.
  [[nodiscard]] exec::task<std::error_code> build_now(Path output,
                                                      OpenContext context) {
    std::optional<Path> requester;
    if (context.requester_pid != 0 &&
        (is_declared(output) || read_inside_directory_output(output))) {
      // Unlocked: it may read /proc.
      requester = m_coordinator->resolve(context.requester_pid);
    }
    co_return co_await build_as(std::move(output), std::move(requester),
                                context.trace_lane);
  }

  // As build_now, for a request already found to come from the build of
  // @a requester, or from none.
  // NOLINTNEXTLINE(misc-no-recursion): see launch_build.
  [[nodiscard]] exec::task<std::error_code> build_as(
      Path output,
      std::optional<Path> requester,
      std::optional<TraceLane> lane) {
    if (read_inside_directory_output(output)) {
      // Brought up to date by the hold on it, so all that is left is to
      // count this as a read of it - and of this file, by a build.
      if (requester.has_value()) {
        record_read(*requester, output);
      }
      co_return std::error_code{};
    }
    if (requester.has_value() && is_declared(output)) {
      record_read(*requester, output);
    }
    // Read all the same, so whatever read it rebuilds once it is resolved.
    if (is_conflicting(output)) {
      co_return std::make_error_code(std::errc::io_error);
    }
    co_return co_await wait_up_to_date(std::move(output), std::move(requester),
                                       lane);
  }

  // Waits, as a request from the build of @a requester or from none, for the
  // build that brings the declared @a output up to date, if it needs one, and
  // returns its error. One abandoned as its output changed is waited through,
  // on to the build that replaced it.
  // NOLINTNEXTLINE(misc-no-recursion): see launch_build.
  [[nodiscard]] exec::task<std::error_code> wait_up_to_date(
      Path output,
      std::optional<Path> requester,
      std::optional<TraceLane> lane) {
    // Replaced only once the next is had, so the build is never seen waited on
    // by nothing between them; and dropped however this ends - stopped, even.
    Wait wait;
    while (true) {
      std::expected<Wait, std::error_code> next =
          bring_up_to_date(output, lane);
      if (!next.has_value()) {
        co_return next.error();
      }
      wait = std::move(*next);
      if (wait.attempt == nullptr) {
        co_return std::error_code{};
      }
      const std::error_code error =
          co_await m_coordinator->wait_as(wait.attempt, requester);
      if (error != superseded()) {
        co_return error;
      }
    }
  }

  exec::task<std::expected<std::shared_ptr<const OpenedFile>, std::error_code>>
  open(Path path, OpenContext context) {
    if (const auto stop = co_await stdexec::get_stop_token();
        stop.stop_requested()) {
      co_return std::unexpected(
          std::make_error_code(std::errc::operation_canceled));
    }
    // Beneath a hold, the file may not be there - or not be what it will be -
    // until its output is.
    if (!held_outputs(path, false).empty()) {
      if (const std::expected<void, std::error_code> held =
              co_await wait_for_holds(path, false, context);
          !held.has_value()) {
        co_return std::unexpected(held.error());
      }
    }
    if (const auto error = co_await build_now(path, context)) {
      co_return std::unexpected(error);
    }
    // Its build may have succeeded just as the path became a conflict, which
    // left only the placeholder in place.
    if (is_conflicting(path)) {
      co_return std::unexpected(std::make_error_code(std::errc::io_error));
    }
    co_return co_await m_structure.open(path);
  }

  void start() {
    std::vector<Path> outputs;
    {
      const std::lock_guard lock(m_mutex);
      if (std::exchange(m_started, true)) {
        return;
      }
      for (auto& [output, declared] : m_outputs) {
        declared.always_built = is_always_built(declared);
        if (declared.always_built) {
          outputs.push_back(output);
        }
      }
    }
    // Unlocked: a build that completes inline calls finish_build from inside.
    // Nothing traced asked for these, so no arrow leads to them.
    for (const Path& output : outputs) {
      start_build(output, std::nullopt);
    }
  }

  [[nodiscard]] bool is_requested(const Path& path) {
    const std::lock_guard lock(m_mutex);
    if (const auto claims = m_conflicts.find(path);
        claims != m_conflicts.end()) {
      return std::ranges::all_of(claims->second, [this](const Claim& claim) {
        return mode_of(claim.build) == BuildMode::requested;
      });
    }
    const Output* declared = find_output(path);
    if (declared == nullptr) {
      if (const std::optional<Path> output = directory_output_of(path)) {
        declared = find_output(*output);
      }
    }
    return declared != nullptr &&
           mode_of(declared->build) == BuildMode::requested;
  }

  // Passes on every change but the rewrite of a `tracing` output. Reading the
  // trace is what rewrites it, so announcing that would have anything that
  // rereads a file when told it changed - an editor showing it, say - reread
  // the trace forever. So is a `status` output, rewritten for a read; one
  // rewritten because what it shows changed is announced, as
  // status_changed() describes.
  [[nodiscard]] Subscription subscribe_to_changes(
      const std::function<void(const DirectoryTreeDiff&)>& callback) {
    std::list<std::function<void(const DirectoryTreeDiff&)>>::iterator ours;
    {
      const std::lock_guard lock(m_subscribers_mutex);
      ours = m_subscribers.emplace(m_subscribers.end(), callback);
    }
    std::optional<Subscription> structure = subscribe_to_structure(callback);
    return Subscription(
        [this, ours, structure = std::move(structure)]() mutable {
          structure.reset();
          const std::lock_guard lock(m_subscribers_mutex);
          m_subscribers.erase(ours);
        });
  }

 private:
  // Tells @a callback of every change to m_structure but the rewrite of a
  // `tracing` or `status` output - the second told of by tell_of().
  [[nodiscard]] Subscription subscribe_to_structure(
      const std::function<void(const DirectoryTreeDiff&)>& callback) {
    return m_structure.subscribe_to_changes(
        [this, callback](const DirectoryTreeDiff& diff) {
          if (diff.everything_dirty) {
            callback(diff);
            return;
          }
          DirectoryTreeDiff filtered = diff;
          {
            // Callers hold at most m_layout_mutex, which comes first.
            const std::lock_guard lock(m_mutex);
            boost::unordered::erase_if(
                filtered.changed_paths, [&](const Path& path) {
                  const Output* const output = find_output(path);
                  return output != nullptr &&
                         Manifest::is_report(output->command.action);
                });
          }
          // Outside m_mutex, so the callback may read back through us.
          if (!filtered.empty()) {
            callback(filtered);
          }
        });
  }

  // Tells every subscriber that @a outputs, all `status` outputs, changed.
  // @pre No lock of the tree's is held.
  void tell_of(std::vector<Path>&& outputs) {
    if (outputs.empty()) {
      return;
    }
    std::vector<std::function<void(const DirectoryTreeDiff&)>> callbacks;
    {
      const std::lock_guard lock(m_subscribers_mutex);
      callbacks.assign(m_subscribers.begin(), m_subscribers.end());
    }
    DirectoryTreeDiff diff;
    for (const Path& output : outputs) {
      diff.changed_paths.insert(output);
    }
    for (const auto& callback : callbacks) {
      callback(diff);
    }
  }

  // A successful build as it is served.
  struct Built {
    // What serves its content: the file its runner left, opened; the output
    // a copy of it copied, as that was then; or bytes it gave, in memory.
    std::shared_ptr<const OpenedFile> file;

    std::size_t size = 0;

    // The hash of its content, worked out only while there is a cache.
    std::string hash;

    // The file its runner left, still to be moved into the cache or deleted.
    ScratchFile scratch;

    // For a directory output, what it serves instead of `file`.
    std::optional<Snapshot> snapshot;

    std::vector<Input> inputs;
  };
  using Outcome = std::expected<Built, BuildFailure>;

  // @a result as it is served, from an opened file: the one its runner left,
  // which reads on whatever becomes of it; @a copied, for a copy of an
  // output; or else its bytes, held in memory. Fails as the build does if that
  // file cannot be opened, or hashed for the cache.
  [[nodiscard]] Outcome ingest(const Path& output,
                               BuildResult result,
                               std::shared_ptr<const OpenedFile> copied) {
    if (!result.has_value()) {
      return std::unexpected(std::move(result.error()));
    }
    Built built{.inputs = std::move(result->inputs)};
    const auto fail = [&built](std::error_code error) {
      return std::unexpected(BuildFailure(error, std::move(built.inputs)));
    };
    if (const auto* const directory =
            std::get_if<DirectoryContent>(&result->content)) {
      std::expected<Snapshot, std::error_code> snapshot =
          take_snapshot(output, directory->path);
      if (!snapshot.has_value()) {
        return fail(snapshot.error());
      }
      built.snapshot = std::move(*snapshot);
      return built;
    }
    if (auto* const file =
            std::get_if<std::filesystem::path>(&result->content)) {
      built.scratch = ScratchFile(*file);
      std::expected<std::shared_ptr<const OpenedFile>, std::error_code> opened =
          OpenedFileUtil::open(*file);
      if (!opened.has_value()) {
        return fail(opened.error());
      }
      copied = std::move(*opened);
    }
    if (copied == nullptr) {
      copied = DirectoryTreeUtil::memory_file(
          std::make_shared<const std::string>(
              std::get<std::string>(std::move(result->content))),
          std::chrono::file_clock::time_point());
    }
    const std::expected<FileInfo, std::error_code> info = copied->stat();
    if (!info.has_value()) {
      return fail(info.error());
    }
    built.size = info->size;
    if (m_cache != nullptr) {
      std::expected<std::string, std::error_code> hash =
          BuildCache::hash(*copied);
      if (!hash.has_value()) {
        return fail(hash.error());
      }
      built.hash = std::move(*hash);
    }
    built.file = std::move(copied);
    return built;
  }

  // What the directory output @a output serves once its command has left
  // @a root as it is: each file in it copied, and each directory beneath it -
  // but a file that holds what it held at the last build, written again or
  // not, which keeps the copy, and mtime, it had, in this run or an earlier
  // one. A symbolic link is taken for the file it names, but not followed into
  // a directory. Fails if @a root cannot
  // be walked, or a file in it copied.
  [[nodiscard]] std::expected<Snapshot, std::error_code> take_snapshot(
      const Path& output,
      const std::filesystem::path& root) {
    Snapshot previous;
    {
      const std::lock_guard lock(m_mutex);
      if (const Output* const declared = find_output(output);
          declared != nullptr && declared->snapshot.has_value()) {
        previous = *declared->snapshot;
      }
    }
    const auto now = std::chrono::file_clock::now();
    Snapshot snapshot{.files = {}, .directories = {}, .taken = now};
    std::error_code error;
    Path parent = output;
    for (std::filesystem::recursive_directory_iterator it(root, error), end;
         !error && it != end; it.increment(error)) {
      const std::filesystem::directory_entry& entry = *it;
      const std::size_t depth(it.depth());
      while (parent.depth() > output.depth() + depth) {
        parent = parent.parent();
      }
      const Path path = parent / entry.path().filename();
      std::filesystem::file_type type = entry.symlink_status(error).type();
      if (!error && type == std::filesystem::file_type::symlink) {
        type = entry.status(error).type();
        if (type == std::filesystem::file_type::directory) {
          continue;
        }
      }
      if (error) {
        break;
      }
      if (type == std::filesystem::file_type::directory) {
        snapshot.directories.insert(path);
        parent = path;
        continue;
      }
      if (type != std::filesystem::file_type::regular) {
        continue;
      }
      const std::filesystem::file_time_type written =
          entry.last_write_time(error);
      const std::uintmax_t size = error ? 0 : entry.file_size(error);
      if (error) {
        break;
      }
      const bool racy = written + k_racy_window > now;
      // Trust an unchanged stamp unless it was racy, and otherwise compare
      // bytes, so a tool that rewrites a file with what it held before does
      // not make it look changed.
      if (const auto kept = previous.files.find(path);
          kept != previous.files.end() && kept->second.written_size == size &&
          ((kept->second.written == written && !kept->second.racy) ||
           same_content(entry.path(), *kept->second.file))) {
        SnapshotFile& reused =
            snapshot.files.emplace(path, kept->second).first->second;
        reused.written = written;
        reused.racy = racy;
        continue;
      }
      std::expected<std::shared_ptr<const OpenedFile>, std::error_code> copy =
          copy_out(entry.path(), root.parent_path());
      if (!copy.has_value()) {
        return std::unexpected(copy.error());
      }
      const std::expected<FileInfo, std::error_code> info = (*copy)->stat();
      if (!info.has_value()) {
        return std::unexpected(info.error());
      }
      std::string hash;
      if (m_cache != nullptr) {
        std::expected<std::string, std::error_code> hashed =
            BuildCache::hash(**copy);
        if (!hashed.has_value()) {
          return std::unexpected(hashed.error());
        }
        hash = std::move(*hashed);
      }
      snapshot.files.emplace(
          path,
          SnapshotFile{.written = written,
                       .written_size = size,
                       .file = std::move(*copy),
                       .served = FileInfo{.size = info->size, .mtime = now},
                       .hash = std::move(hash),
                       .racy = racy});
    }
    if (error) {
      return std::unexpected(error);
    }
    return snapshot;
  }

  // Whether the file @a path holds the bytes @a copy reads. False if either
  // cannot be read.
  [[nodiscard]] static bool same_content(const std::filesystem::path& path,
                                         const OpenedFile& copy) {
    const std::expected<std::shared_ptr<const OpenedFile>, std::error_code>
        file = OpenedFileUtil::open(path);
    if (!file.has_value()) {
      return false;
    }
    constexpr std::size_t k_chunk = std::size_t{64} * 1024;
    for (Offset offset = 0;; offset += static_cast<Offset>(k_chunk)) {
      const std::expected<std::string, std::error_code> ours =
          DirectoryTreeUtil::wait_read((*file)->read(offset, k_chunk));
      const std::expected<std::string, std::error_code> theirs =
          DirectoryTreeUtil::wait_read(copy.read(offset, k_chunk));
      if (!ours.has_value() || !theirs.has_value() || *ours != *theirs) {
        return false;
      }
      if (ours->size() < k_chunk) {
        return true;
      }
    }
  }

  // A copy of the file @a from, opened, made in @a scratch and deleted from
  // there at once, so it is read through the handle alone and nothing a
  // later build does to @a from reaches it.
  [[nodiscard]] static std::expected<std::shared_ptr<const OpenedFile>,
                                     std::error_code>
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): as named above
  copy_out(const std::filesystem::path& from,
           const std::filesystem::path& scratch) {
    static std::atomic<std::uint64_t> next = 0;
    const std::expected<std::shared_ptr<const OpenedFile>, std::error_code>
        source = OpenedFileUtil::open(from);
    if (!source.has_value()) {
      return std::unexpected(source.error());
    }
    const std::filesystem::path to =
        scratch / std::format("copy-{}.tmp", ++next);
    const ScratchFile deleted(to);
    if (const std::error_code error =
            DirectoryTreeUtil::write_file(to, **source)) {
      return std::unexpected(error);
    }
    return OpenedFileUtil::open(to);
  }

  // A successful build to keep in the cache, as finish_build found it.
  struct Keep {
    Command command;
    std::vector<Input> inputs;
    std::chrono::file_clock::time_point mtime;
    std::uint64_t generation = 0;
  };

  // A build claimed under m_mutex, for launch_build to start once it is
  // released.
  struct Launch {
    Path output;
    BuildCoordinator::AttemptPtr attempt;
    Command command;
    std::uint64_t build_id = 0;

    // The trace row whose span asked for the build, which its arrow is drawn
    // from. Without one there is no arrow, since there is no span to bind it
    // to.
    std::optional<TraceLane> origin;
  };

  // A build to wait on, or none, counted as waited on while this lives.
  struct Wait {
    BuildCoordinator::AttemptPtr attempt;
    std::shared_ptr<const Waiting> counted;
  };

  // The build that brings @a output up to date, as build_now describes, or none
  // if it is up to date already or not declared - or, with BuildMode::once, the
  // error of its last build if that failure stands, decided under the same lock
  // as claiming a build, so a failure that comes to stand meanwhile is never
  // built again. A build started here is traced as asked for by @a origin's
  // span.
  // NOLINTNEXTLINE(misc-no-recursion): see launch_build.
  std::expected<Wait, std::error_code> bring_up_to_date(
      const Path& output,
      std::optional<TraceLane> origin) {
    Wait wait;
    std::optional<Launch> launch;
    bool status_output = false;
    {
      const std::lock_guard lock(m_mutex);
      const Output* const declared = find_output(output);
      if (declared == nullptr) {
        return wait;
      }
      status_output = declared->command.action == Manifest::Action::Status;
    }
    // Built by nobody, so never stale - unless its rule changed since, which
    // read_status() finds, and the output is brought up to date as any other.
    if (status_output && read_status(output)) {
      return wait;
    }
    {
      const std::lock_guard lock(m_mutex);
      Output* const declared = find_output(output);
      // Changed back to `status`, even: served as it is.
      if (declared == nullptr ||
          declared->command.action == Manifest::Action::Status) {
        return wait;
      }
      declared->opened = true;
      declared->unread_since.reset();

      // Never in flight: only a change, which ends it, lets it build again.
      if (declared->failure.has_value() && declared->failure->stands) {
        return std::unexpected(declared->failure->error);
      }

      auto active = m_active_builds.find(output);
      if (active == m_active_builds.end()) {
        // A trace is out of date the moment anything else happens, so each open
        // takes a fresh one.
        if (!declared->stale &&
            declared->command.action != Manifest::Action::Tracing) {
          if (const auto applying = m_applying.find(output);
              applying != m_applying.end()) {
            wait.attempt = applying->second;
          }
          return wait;
        }
        launch = claim_build(output, *declared, ActiveBuild());
        launch->origin = origin;
        active = m_active_builds.find(output);
      }
      ActiveBuild& build = active->second;
      // Changed since it was claimed.
      if (declared->stale && build.next == nullptr) {
        build.next = m_coordinator->create_attempt(output, build.attempt);
      }
      // Counted before the build can start, so that a change landing before the
      // caller's wait is registered still finds it waited on.
      wait = Wait{.attempt = declared->stale ? build.next : build.attempt,
                  .counted = build.waiters};
    }
    // Unlocked: a build that completes inline calls finish_build from inside.
    if (launch.has_value()) {
      launch_build(std::move(*launch));
    }
    return wait;
  }

  // The build, as @a self, of a copy of the output @a source, which on success
  // sets @a copied to the version of @a source it copied - shared, not read.
  // NOLINTNEXTLINE(misc-no-recursion): see launch_build.
  exec::task<BuildResult> copy_output(
      Path source,
      BuildCoordinator::AttemptPtr self,
      std::optional<TraceLane> lane,
      std::shared_ptr<std::shared_ptr<const OpenedFile>> copied) {
    const Path reader = BuildCoordinator::output_of(self);
    const std::expected<void, std::error_code> held =
        co_await wait_for_holds(source, false, reader, lane);
    // Its input even if the copy fails, so the original building retries it -
    // or, for a conflict, resolving it does, and for one not declared, its
    // being declared. Only now, as what declared it while this waited is no
    // change to what this copies.
    record_read(reader, source);
    if (!held.has_value()) {
      co_return std::unexpected(BuildFailure(held.error()));
    }
    if (is_conflicting(source)) {
      co_return std::unexpected(
          BuildFailure(std::make_error_code(std::errc::io_error)));
    }
    if (const std::string_view reason = why_not_copyable(source);
        !reason.empty()) {
      co_return std::unexpected(BuildFailure(
          make_error_code(BuildError::copy_source_unreadable), {},
          std::format("cannot copy [{}]: {}\n", as_input(source), reason)));
    }
    if (const std::error_code error =
            co_await wait_up_to_date(source, reader, lane)) {
      co_return std::unexpected(BuildFailure(error));
    }
    std::expected<std::shared_ptr<const OpenedFile>, std::error_code> opened =
        co_await m_structure.open(source);
    if (!opened.has_value()) {
      co_return std::unexpected(BuildFailure(opened.error()));
    }
    *copied = std::move(*opened);
    co_return BuildOutput{};
  }

  // Why the output @a source, claimed by no more than one rule, cannot be
  // copied - which the manifest is rejected for, unless a generated one could
  // have declared it - or nothing if it can be.
  [[nodiscard]] std::string_view why_not_copyable(const Path& source) {
    const std::lock_guard lock(m_mutex);
    const Output* const declared = find_output(source);
    if (declared == nullptr) {
      return "it is not declared";
    }
    return declared->command.directory_output ? "it is a directory output" : "";
  }

  // The outputs that hold a look at @a path - or, if @a listing, a listing of
  // it - as what is there is not known until they are built: a directory
  // output, for what is in it, and a generated manifest, for what is in the
  // directory of outputs it fills - and for that directory itself, unless it
  // is known to be there. What holds a look at such an output holds this too,
  // as it may be what declares it. Each comes after those that hold it, and
  // otherwise outermost first, leaving out each that is up to date, and so
  // nothing to wait for - or not declared, though it may be once those before
  // it are built.
  [[nodiscard]] std::vector<Path> held_outputs(const Path& path, bool listing) {
    std::vector<Path> held;
    std::unordered_set<Path> seen;
    const std::lock_guard lock(m_mutex);
    add_held(held, seen, path, listing);
    return held;
  }

  // Adds to @a held what held_outputs() gives, but for what is in @a seen, to
  // which it adds every output it considers. @pre m_mutex is held.
  // NOLINTNEXTLINE(misc-no-recursion): ends, as each output is seen once
  void add_held(std::vector<Path>& held,
                std::unordered_set<Path>& seen,
                const Path& path,
                bool listing) const {
    std::vector<std::pair<std::size_t, Path>> holding;
    const bool known = !listing && m_generated_directories.contains(path);
    for (const auto& [output, directories] : m_generated) {
      for (const Path& directory : directories) {
        if (path.is_within(directory) && !(known && path == directory)) {
          holding.emplace_back(directory.depth(), output);
        }
      }
    }
    if (const std::optional<Path> output =
            directory_output_of(listing ? path : path.parent())) {
      holding.emplace_back(output->depth(), *output);
    }
    std::ranges::stable_sort(holding, {},
                             &decltype(holding)::value_type::first);
    for (const Path& output : holding | std::views::values) {
      if (!seen.insert(output).second) {
        continue;
      }
      add_held(held, seen, output, false);
      if (awaits_build(output) && !passed_over_locked(output)) {
        held.push_back(output);
      }
    }
  }

  // Whether an open of @a output would wait, or fail, rather than serve what
  // is there: it is claimed by more than one rule, or built by a command and
  // stale or building - or, for a generated manifest, its rules are not in
  // place yet.
  // @pre m_mutex is held.
  [[nodiscard]] bool awaits_build(const Path& output) const {
    if (m_conflicts.contains(output)) {
      return true;
    }
    const Output* const declared = find_output(output);
    return declared != nullptr &&
           declared->command.action != Manifest::Action::Status &&
           (declared->stale || m_active_builds.contains(output) ||
            m_applying.contains(output));
  }

  // Brings each output that holds a look at @a path, as held_outputs() gives
  // them for @a listing, up to date in turn, as an open of it for @a context
  // would, and fails as the first that fails does - except for the output whose
  // own build asks, which would only be waiting on itself. Building one may
  // declare another that holds the look, which is waited for in turn, but none
  // is waited for twice, so one that keeps changing does not hold it forever.
  exec::task<std::expected<void, std::error_code>>
  wait_for_holds(Path path, bool listing, OpenContext context) {
    std::optional<Path> requester;
    if (context.requester_pid != 0) {
      // Unlocked: it may read /proc.
      requester = m_coordinator->resolve(context.requester_pid);
    }
    co_return co_await wait_for_holds(std::move(path), listing,
                                      std::move(requester), context.trace_lane);
  }

  // As above, for a look already found to come from the build of
  // @a requester, or from none.
  // NOLINTNEXTLINE(misc-no-recursion): see launch_build.
  exec::task<std::expected<void, std::error_code>> wait_for_holds(
      Path path,
      bool listing,
      std::optional<Path> requester,
      std::optional<TraceLane> lane) {
    std::unordered_set<Path> waited;
    if (requester.has_value()) {
      waited.insert(*requester);
    }
    while (true) {
      // Asked again after each, as its build may change what holds the look.
      const std::vector<Path> outputs = held_outputs(path, listing);
      const auto next = std::ranges::find_if(outputs, [&](const Path& output) {
        return !waited.contains(output);
      });
      if (next == outputs.end()) {
        co_return std::expected<void, std::error_code>{};
      }
      const Path& output = *next;
      waited.insert(output);
      if (const std::error_code error =
              co_await build_as(output, requester, lane);
          error && !passed_over(output)) {
        co_return std::unexpected(error);
      }
    }
  }

  // Whether @a output is a generated manifest whose last build failed, and is
  // not being built again: its last good rules stand in for it, so a lookup
  // waits for nothing. @pre m_mutex is held.
  [[nodiscard]] bool passed_over_locked(const Path& output) const {
    const Output* const declared = find_output(output);
    return declared != nullptr && declared->failure.has_value() &&
           m_generated.contains(output) && !m_active_builds.contains(output);
  }

  // The mode of an output whose rule asks for @a build: that, or m_mode without
  // one. With BuildMode::once nothing is built for later reads, so there
  // BuildMode::predicted is no different.
  [[nodiscard]] BuildMode mode_of(std::optional<BuildMode> build) const {
    if (m_mode == BuildMode::once && build == BuildMode::predicted) {
      return m_mode;
    }
    return build.value_or(m_mode);
  }

  // Whether @a declared, the output at @a output, is built whether or not it is
  // ever opened: once started, if its mode is BuildMode::all and it is no
  // report.
  // @pre m_mutex is held.
  [[nodiscard]] bool is_always_built(const Output& declared) const {
    return m_started && !Manifest::is_report(declared.command.action) &&
           mode_of(declared.build) == BuildMode::all;
  }

  // Whether a change to the inputs of @a declared, the output at @a output - or
  // a failure of its build - builds it again without anyone opening it. A
  // generated manifest always is, as the rules it declares are needed to look
  // anything up beneath it, as is one built without being opened at all.
  // Otherwise one that has been opened is, unless its mode is to build it only
  // when opened (BuildMode::requested or BuildMode::once) - or is
  // BuildMode::predicted, and a build of it nobody waited on has gone unread
  // for m_unread_timeout.
  // @pre m_mutex is held.
  [[nodiscard]] bool rebuilds_unasked(const Path& output,
                                      const Output& declared) const {
    if (m_generated.contains(output) || declared.always_built) {
      return true;
    }
    const BuildMode mode = mode_of(declared.build);
    return mode != BuildMode::requested && mode != BuildMode::once &&
           !unread_too_long(declared) && declared.opened;
  }

  // Whether the mode of @a output is BuildMode::predicted and a build of it
  // nobody waited on has gone unread for m_unread_timeout - so whoever watches
  // it was told it changed when that build was published, and has not read it
  // since.
  // @pre m_mutex is held.
  [[nodiscard]] bool unread_too_long(const Output& output) const {
    return mode_of(output.build) == BuildMode::predicted &&
           output.unread_since.has_value() &&
           std::chrono::steady_clock::now() - *output.unread_since >=
               m_unread_timeout;
  }

  // As passed_over_locked(), taking m_mutex.
  [[nodiscard]] bool passed_over(const Path& output) {
    const std::lock_guard lock(m_mutex);
    return passed_over_locked(output);
  }

  // The declared output at @a path, or null if there is none.
  // @pre m_mutex is held.
  [[nodiscard]] const Output* find_output(const Path& path) const {
    const auto it = m_outputs.find(path);
    return it == m_outputs.end() ? nullptr : &it->second;
  }
  [[nodiscard]] Output* find_output(const Path& path) {
    const auto it = m_outputs.find(path);
    return it == m_outputs.end() ? nullptr : &it->second;
  }

  // Whether @a output is a path the manifest declares, whether one rule
  // claims it or more than one.
  [[nodiscard]] bool is_declared(const Path& output) {
    const std::lock_guard lock(m_mutex);
    return m_outputs.contains(output) || m_conflicts.contains(output);
  }

  // Whether @a path lies inside a directory output - so not the output
  // itself - and if so, counts its being opened as an open of that output,
  // whose readers read it still: rebuilt unasked, and not left unread.
  [[nodiscard]] bool read_inside_directory_output(const Path& path) {
    const std::lock_guard lock(m_mutex);
    const std::optional<Path> output = directory_output_of(path.parent());
    if (output.has_value()) {
      Output& declared = m_outputs.at(*output);
      declared.opened = true;
      declared.unread_since.reset();
    }
    return output.has_value();
  }

  // The directory output @a path is or lies within, if there is one. There is
  // at most one, as a rule claiming a path inside another's is a conflict.
  // @pre m_mutex is held.
  [[nodiscard]] std::optional<Path> directory_output_of(Path path) const {
    if (m_directory_outputs.empty()) {
      return std::nullopt;
    }
    while (!path.empty() && !m_directory_outputs.contains(path)) {
      path = path.parent();
    }
    return path.empty() ? std::nullopt : std::optional(std::move(path));
  }

  // Whether more than one rule claims @a output.
  [[nodiscard]] bool is_conflicting(const Path& output) {
    const std::lock_guard lock(m_mutex);
    return m_conflicts.contains(output);
  }

  // Whether opening @a output fails for now: its last build failed, or more
  // than one rule claims it.
  // @pre m_mutex is held.
  [[nodiscard]] bool is_failing(const Path& output) const {
    const Output* const declared = find_output(output);
    return (declared != nullptr && declared->failure.has_value()) ||
           m_conflicts.contains(output);
  }

  // The entry in the reads of @a build for @a output, made now if this is the
  // first time it looks at it. @pre m_mutex is held.
  ActiveBuild::Read& note_read(ActiveBuild& build, const Path& output) {
    const auto [read, is_new] = build.reads.try_emplace(as_input(output));
    if (is_new) {
      read->second.since = ++m_moment;
    }
    return read->second;
  }

  // Records that the build of @a reader opened @a output, if that build is one
  // of ours under way.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): named by the comment
  void record_read(const Path& reader, const Path& output) {
    const std::lock_guard lock(m_mutex);
    if (const auto active = m_active_builds.find(reader);
        active != m_active_builds.end()) {
      note_read(active->second, output);
      active->second.saw_replaced.erase(output);
    }
    // It reads the output once up to date, whatever it saw before.
    if (Output* const declared = find_output(output)) {
      declared->saw_out_of_date.erase(reader);
    }
  }

  // Marks @a declared, the output at @a output, as building, and returns what
  // launch_build needs to start it. Whatever waits on @a previous, its build
  // that just ended, or on the build to follow that, goes on to wait on this.
  // @pre m_mutex is held; the output is idle.
  Launch claim_build(const Path& output,
                     Output& declared,
                     ActiveBuild previous) {
    declared.stale = false;
    ActiveBuild build;
    build.command = declared.command;
    build.attempt = previous.next != nullptr
                        ? std::move(previous.next)
                        : m_coordinator->create_attempt(output);
    build.began = ++m_moment;
    build.generation = declared.generation;
    build.waiters = previous.waiters != nullptr
                        ? std::move(previous.waiters)
                        : std::make_shared<const Waiting>();
    build.abandoned_in_a_row = previous.abandoned_in_a_row;
    Launch launch{
        .output = output, .attempt = build.attempt, .command = build.command};
    m_active_builds.emplace(output, std::move(build));
    // A `tracing` output is left out of the trace, whose snapshot would
    // otherwise always hold its own unfinished build, and so is a `status`
    // output, which is no build either.
    if (!Manifest::is_report(launch.command.action)) {
      launch.build_id = ++m_last_build_id;
    }
    return launch;
  }

  // Starts @a output's build if it is declared, stale and idle, and its last
  // did not leave a failure that stands, traced as asked for by @a origin's
  // span.
  // NOLINTNEXTLINE(misc-no-recursion): see launch_build.
  void start_build(const Path& output, std::optional<TraceLane> origin) {
    std::optional<Launch> launch;
    {
      const std::lock_guard lock(m_mutex);
      Output* const declared = find_output(output);
      if (declared == nullptr || !declared->stale ||
          m_active_builds.contains(output) ||
          (declared->failure.has_value() && declared->failure->stands)) {
        return;
      }
      launch = claim_build(output, *declared, ActiveBuild());
    }
    launch->origin = origin;
    launch_build(std::move(*launch));
  }

  // Recursive with finish_build: a build that completes inline and finds its
  // output went stale meanwhile starts the next one. Each round needs another
  // change to the output's inputs, or an open waiting on the next, so it
  // cannot run away.
  // NOLINTNEXTLINE(misc-no-recursion)
  void launch_build(Launch launch) {
    const Path output = launch.output;
    const std::uint64_t build_id = launch.build_id;

    // Served by the tree itself rather than the runner. A status report is
    // filled in by finish_build, under the lock that orders it with
    // write_status, so it cannot overwrite a newer one.
    if (Manifest::is_report(launch.command.action)) {
      auto content = std::make_shared<const std::string>(
          launch.command.action == Manifest::Action::Tracing ? trace_snapshot()
                                                             : std::string());
      const std::size_t size = content->size();
      finish_build(
          output, std::nullopt,
          Built{.file = DirectoryTreeUtil::memory_file(
                    std::move(content), std::chrono::file_clock::time_point()),
                .size = size});
      return;
    }

    // Waiting its turn, now.
    status_changed();

    std::optional<TraceLane> lane;
    if (Tracer* const tracer = g_tracer) {
      // The arrow leaves whatever asked for this output - an open, a source
      // change that dirtied it, a build copying it - and arrives at the
      // build's own row.
      lane = m_build_lanes.take(*tracer, ProcessInfo::self());
      if (launch.origin.has_value()) {
        tracer->flow_out(*launch.origin, "build", "build", build_id);
      }
      TraceArgs args;
      args.add("action", Manifest::action_name(launch.command.action));
      args.add("command", launch.command.text);
      tracer->begin(*lane, "build", output, args);
      if (launch.origin.has_value()) {
        tracer->flow_in(*lane, "build", "build", build_id);
      }
    }

    // What a copy of an output copied, once it has.
    auto copied = std::make_shared<std::shared_ptr<const OpenedFile>>();
    std::optional<AttemptSender> build;
    try {
      // A copy of another output is served by the tree too.
      const bool copies_output =
          launch.command.action == Manifest::Action::Copy &&
          launch.command.text.starts_with(k_generated_prefix);
      BuildSender work =
          copies_output
              ? BuildSender(stdexec::write_env(
                    copy_output(std::string_view(launch.command.text)
                                    .substr(k_generated_prefix.size()),
                                launch.attempt, lane, copied),
                    stdexec::prop{stdexec::get_start_scheduler,
                                  stdexec::inline_scheduler{}}))
              : m_runner(std::move(launch.command));
      // Running once it has a permit, which is when the coordinator starts it.
      BuildSender running =
          stdexec::just() |
          stdexec::let_value([this, output, work = std::move(work)]() mutable {
            {
              const std::lock_guard lock(m_mutex);
              if (const auto active = m_active_builds.find(output);
                  active != m_active_builds.end()) {
                active->second.running = true;
              }
            }
            status_changed();
            return std::move(work);
          });
      build.emplace(m_coordinator->run(launch.attempt, std::move(running)));
    } catch (...) {
      finish_build(output, lane,
                   std::unexpected(to_error_code(std::current_exception())));
      return;
    }

    // Started, not awaited, and outside the lock: a build that completes inline
    // re-enters finish_build from within spawn. Every way a build can end is
    // turned into a result, so a waiting open() is always released.
    stdexec::spawn(
        std::move(*build) |
            stdexec::upon_error([](const std::exception_ptr& error) noexcept {
              return BuildResult(
                  std::unexpected(BuildFailure(to_error_code(error))));
            }) |
            stdexec::upon_stopped([]() noexcept {
              return BuildResult(std::unexpected(BuildFailure(
                  std::make_error_code(std::errc::operation_canceled))));
            }) |
            // Recording a result allocates; with nowhere left to report that
            // to, a failure there ends the process, as it would on any thread.
            // Taking in what it built reaches the disk, so happens here,
            // where the build completed, rather than under a lock.
            stdexec::then(
                // NOLINTNEXTLINE(bugprone-exception-escape)
                [this, output, lane, copied](BuildResult result) noexcept {
                  finish_build(output, lane,
                               ingest(output, std::move(result), *copied));
                }),
        m_builds.get_token());
  }

  // Records the outcome of the build of @a output under way, then hands it to
  // everything waiting on it. @a lane is the row its span is open on, or
  // nullopt for one left out of the trace. One abandoned records nothing, and
  // those waiting on it go on to the build started to replace it.
  // NOLINTNEXTLINE(misc-no-recursion): see launch_build.
  void finish_build(const Path& output,
                    std::optional<TraceLane> lane,
                    Outcome result) {
    // A build stopped built nothing, and may have been as the tree is going.
    const bool canceled = !result.has_value() &&
                          result.error().error == std::errc::operation_canceled;
    const std::vector<Input>& inputs =
        result.has_value() ? result->inputs : result.error().inputs;
    bool abandoned = false;
    // Found out of date before anything is published, so that whatever waits
    // on it goes on to the next build. Repeated at most once, as it is stale
    // after that.
    while (true) {
      {
        const std::lock_guard lock(m_mutex);
        const ActiveBuild& build = m_active_builds.at(output);
        Output* const declared = find_output(output);
        abandoned = build.abandoned;
        if (abandoned || canceled || declared == nullptr || declared->stale ||
            Manifest::is_report(declared->command.action) ||
            !ended_out_of_date(output, *declared, build, inputs)) {
          // In the same breath, so that a change is either among those just
          // looked through or finds what this read.
          if (!abandoned && declared != nullptr) {
            record_inputs(output, *declared, result);
            // Built for nobody, so it is up to its readers - told as it is
            // published - to show they still want it. Before it is published,
            // so a read of what it built counts.
            if (mode_of(declared->build) == BuildMode::predicted &&
                !is_waited_on(build) && !declared->unread_since.has_value()) {
              declared->unread_since = std::chrono::steady_clock::now();
            }
          }
          break;
        }
      }
      invalidate({output});
    }
    if (abandoned) {
      // Built from what the output no longer is, so nothing of it is kept:
      // not its content, what it read, nor how it failed. One abandoned only
      // once it is past this point is published as it would have been, as
      // what it built is already being served.
      result = std::unexpected(BuildFailure(superseded()));
    }
    // What to keep in the cache once waiters are released, if anything.
    std::optional<Keep> keep;
    // What saw the output before this build and has ended, so is out of date
    // once it is in place - and the output itself, if another that its own
    // build saw was built as that ended.
    std::vector<Path> outdated;
    if (result.has_value()) {
      const LayoutLock layout(m_layout_mutex, this);
      bool declared = false;
      const auto built_at = std::chrono::file_clock::now();
      {
        const std::lock_guard lock(m_mutex);
        // Its rule may have left the manifest mid-build - or made its output
        // a directory where it was a file, or the other way about, which
        // what it built is not.
        Output* const built = find_output(output);
        declared = built != nullptr && built->command.directory_output ==
                                           result->snapshot.has_value();
        if (declared) {
          if (built->command.action == Manifest::Action::Status) {
            auto report =
                std::make_shared<const std::string>(status_report_locked());
            result->size = report->size();
            result->file = DirectoryTreeUtil::memory_file(
                std::move(report), std::chrono::file_clock::time_point());
          }
          if (m_cache != nullptr &&
              !Manifest::is_report(built->command.action)) {
            // Before any waiter is released, so a build reading this output
            // finds the hash of what it read - for a directory output, which
            // has none, in each file of the snapshot published below.
            auto mtime = built_at;
            if (const std::optional<Snapshot>& snapshot = result->snapshot;
                snapshot.has_value()) {
              mtime = snapshot->taken;
            } else {
              built->hash = result->hash;
            }
            keep = Keep{.command = built->command,
                        .inputs = result->inputs,
                        .mtime = mtime,
                        .generation = m_active_builds.at(output).generation};
          }
        }
      }
      // Outside m_mutex: write_file notifies subscribers, who may read back
      // through us.
      if (declared) {
        if (const std::function<void()> hook = take_before_publish()) {
          hook();
        }
        if (const std::optional<Snapshot>& snapshot = result->snapshot;
            snapshot.has_value()) {
          publish_snapshot(output, *snapshot);
        } else {
          m_structure.write_file(
              output, result->file,
              FileInfo{.size = result->size, .mtime = built_at});
        }
      }
      // A file the runner left that the cache will not take goes now, the
      // open file serving it reading on, before anything waiting is released.
      if (!keep.has_value()) {
        result->scratch = ScratchFile();
      }
    }

    std::optional<Launch> next;
    BuildCoordinator::AttemptPtr attempt;
    BuildCoordinator::AttemptPtr orphaned;
    std::error_code orphaned_error =
        std::make_error_code(std::errc::no_such_file_or_directory);
    std::string failure_report;
    std::string unsettled_report;
    {
      const std::lock_guard lock(m_mutex);
      Output* const declared = find_output(output);
      if (!abandoned) {
        failure_report = record_outcome(
            output, declared, m_active_builds.at(output).command, result);
      }
      // Only now it is in place, and under the lock that ends its being in
      // flight, so that a look at it finds it up to date or is taken here.
      if (result.has_value() && declared != nullptr) {
        for (const Path& reader :
             std::exchange(declared->saw_out_of_date, {})) {
          // One under way may yet open it.
          if (const auto active = m_active_builds.find(reader);
              active != m_active_builds.end()) {
            active->second.saw_replaced.insert(output);
          } else {
            outdated.push_back(reader);
          }
        }
      }
      ActiveBuild ended = std::move(m_active_builds.extract(output).mapped());
      drop_recent_changes();
      attempt = std::move(ended.attempt);
      if (declared == nullptr) {
        // Removed mid-build: nothing to record or rebuild, and whatever waits
        // on a next build never gets one.
        orphaned = std::move(ended.next);
        // Or claimed by another rule too, which opening it fails as.
        if (m_conflicts.contains(output)) {
          orphaned_error = std::make_error_code(std::errc::io_error);
        }
        // With no build to replace it, what waits on it is told as much.
        if (abandoned) {
          result = std::unexpected(BuildFailure(orphaned_error));
        }
      } else {
        // Nothing but a change to its inputs or rule marks an output stale
        // while its build runs, so one stale now changed mid-build: rebuild it
        // if it is rebuilt unasked, or if an open waits on the next build. A
        // failure is retried the same way, as the change may be its fix -
        // unless it was stopped, as the tree is going. A change to an input no
        // earlier build is known to have read was found as this one ended,
        // above.
        const bool changed = declared->stale;
        const bool stopped = canceled && !abandoned;
        if (declared->unsettled.has_value() && !stopped) {
          if (changed || abandoned) {
            ++declared->unsettled->builds;
          } else {
            declared->unsettled.reset();
          }
        }
        if (!changed && !stopped && !ended.saw_replaced.empty()) {
          outdated.push_back(output);
        }
        // Nothing has changed since it started that a retry would see.
        if (m_mode == BuildMode::once && !abandoned && !changed && !stopped &&
            declared->failure.has_value()) {
          declared->failure->stands = true;
        }
        // A failed build stays stale, so a later open or input change retries -
        // unless its rule became a report's mid-build, which nobody builds.
        if (!result.has_value() &&
            !Manifest::is_report(declared->command.action)) {
          declared->stale = true;
        }
        if (!abandoned) {
          ended.abandoned_in_a_row = 0;
        }
        if (abandoned || ended.next != nullptr) {
          next = claim_build(output, *declared, std::move(ended));
        } else if (changed && !stopped && rebuilds_unasked(output, *declared)) {
          if (!declared->unsettled.has_value() ||
              declared->unsettled->builds <= k_max_unsettled_in_a_row) {
            next = claim_build(output, *declared, std::move(ended));
          } else if (!std::exchange(declared->unsettled->told, true)) {
            append_unsettled(unsettled_report, output, declared->command,
                             declared->unsettled->builds);
          }
        } else if (result.has_value() && m_generated.contains(output)) {
          m_applying.insert_or_assign(output, attempt);
        }
      }
    }
    // Before the release, so whoever opened the output can find it reported.
    // Finished, so no longer building, whatever happened.
    status_changed();
    for (const std::string* const report :
         {&failure_report, &unsettled_report}) {
      if (!report->empty() && m_on_build_failure) {
        m_on_build_failure(*report);
      }
    }

    // A generated manifest's rules are in place too before anything waiting
    // on it - a lookup in its directory of outputs - is released.
    if (result.has_value()) {
      reload_after_build(output);
      const std::lock_guard lock(m_mutex);
      // Another build of it may have finished since, and be waiting its turn.
      if (const auto applying = m_applying.find(output);
          applying != m_applying.end() && applying->second == attempt) {
        m_applying.erase(applying);
      }
    }

    // Only now the content is in place may a waiting open() be released.
    m_coordinator->complete(
        attempt, result.has_value() ? std::error_code() : result.error().error);
    if (orphaned != nullptr) {
      m_coordinator->complete(orphaned, orphaned_error);
    }

    // After the release, as nothing waiting needs it. A file the runner left
    // that the cache does not take goes with `result`.
    if (keep.has_value()) {
      keep_in_cache(output, *result, *keep);
    }

    if (lane.has_value()) {
      TraceArgs args;
      args.add("result", result.has_value() ? std::string("ok")
                                            : result.error().error.message());
      g_tracer->end(*lane, "build", output, args);
      // Only now the span is closed may another build take this row.
      m_build_lanes.give_back(*lane);
    }

    // Once nothing is held, as an unasked rebuild of one may start here.
    if (!outdated.empty()) {
      invalidate(std::move(outdated));
    }

    if (next.has_value()) {
      launch_build(std::move(*next));
    }
  }

  // Serves @a snapshot as what the directory output @a output holds, in
  // place of what it held: what is gone from it removed, each directory new to
  // it made, and each file written that is new or not the copy it was.
  // Whatever is left alone is not touched, so its subscribers hear only of
  // what changed. @pre m_layout_mutex is held, and not m_mutex.
  void publish_snapshot(const Path& output, const Snapshot& snapshot) {
    Snapshot previous;
    {
      const std::lock_guard lock(m_mutex);
      Output& declared = m_outputs.at(output);
      if (declared.serves_snapshot && declared.snapshot.has_value()) {
        previous = std::move(*declared.snapshot);
      }
      declared.snapshot = snapshot;
      declared.serves_snapshot = true;
    }

    if (!m_structure.status_sync(output).has_value()) {
      ensure_parent_directories(m_structure, output);
      m_structure.make_directory(output);
    }
    // Deepest first, so a directory is emptied before it goes.
    for (const auto& [path, file] : previous.files) {
      if (!snapshot.files.contains(path) &&
          m_structure.status_sync(path).has_value()) {
        m_structure.remove(path);
      }
    }
    for (const Path& path : std::views::reverse(previous.directories)) {
      if (!snapshot.directories.contains(path) &&
          m_structure.status_sync(path).has_value()) {
        m_structure.remove(path);
      }
    }
    // Parents first, as a set orders them.
    for (const Path& path : snapshot.directories) {
      if (!m_structure.status_sync(path).has_value()) {
        m_structure.make_directory(path);
      }
    }
    for (const auto& [path, file] : snapshot.files) {
      if (const auto before = previous.files.find(path);
          before != previous.files.end() && before->second.file == file.file) {
        continue;
      }
      m_structure.write_file(path, file.file, file.served);
    }
  }

  // Appends @a failure, of @a output's build by @a command, as a report gives
  // it: a line saying what failed and why, followed by what it wrote to
  // standard error, indented. If @a input_failing - the failed output it read
  // still is - a copy of that output gets the line alone, naming it, while a
  // command's line names it as well, beside its own reason.
  static void append_failure(std::string& report,
                             const Path& output,
                             const Command& command,
                             const Failure& failure,
                             bool input_failing) {
    append_output(report, output);
    const bool blamed = input_failing && failure.failed_input.has_value();
    if (blamed && copied_output(command) == failure.failed_input) {
      report += " failed because ";
      append_output(report, *failure.failed_input);
      report += " failed\n";
      return;
    }
    report += " failed (";
    append_reason(report, failure.error);
    if (blamed) {
      report += "; it read ";
      append_output(report, *failure.failed_input);
      report += ", which failed";
    }
    report += "): ";
    append_command(report, command);
    report += '\n';
    append_indented(report, failure.standard_error);
  }

  // Appends that @a output, built by @a command, is no longer rebuilt unasked,
  // as each of its last @a builds builds ended out of date.
  static void append_unsettled(std::string& report,
                               const Path& output,
                               const Command& command,
                               unsigned builds) {
    append_output(report, output);
    report += std::format(
        " is out of date but will not be rebuilt until it is opened or an "
        "input changes, as something it reads changed during each of its last "
        "{} builds: ",
        builds);
    append_command(report, command);
    report +=
        "\n    a command that writes a file it reads, or reads an output whose "
        "command does, is never up to date\n";
  }

  // Appends that @a output is claimed by more than one rule, as a report gives
  // it: a line naming it, followed by each of @a claims, indented, as
  // `build.makebelieve:LINE: <rule>`, then what a pattern matched and, for a
  // rule that would make a directory of @a output a file, which.
  static void append_conflict(std::string& report,
                              const Path& output,
                              const std::vector<Claim>& claims) {
    append_output(report, output);
    report += " is claimed by more than one rule:\n";
    for (const Claim& claim : claims) {
      report +=
          std::format("    {}:{}: {}", claim.file, claim.line, claim.rule);
      const bool matched = !claim.matched.empty();
      const bool above = claim.command.output != output;
      if (matched || above) {
        report += " (";
        if (matched) {
          report += "matching ";
          report += std::format("{}", claim.matched);
        }
        if (above) {
          report += matched ? "; it makes " : "it makes ";
          append_output(report, claim.command.output);
          report += claim.command.directory_output ? " a directory output"
                                                   : " a file";
        }
        report += ')';
      }
      report += '\n';
    }
  }

  // The output @a command copies, if it copies one.
  static std::optional<Path> copied_output(const Command& command) {
    return command.action == Manifest::Action::Copy
               ? output_named_by(command.text)
               : std::nullopt;
  }

  // Records how a build by @a ran of @a output - @a declared, or null if its
  // rule went - turned out, as @a result says: a success clears any failure it
  // had, a failure replaces it - unless the rule changed mid-build, when it
  // says nothing of the rule now. Returns the failure as append_failure() gives
  // it, for the build failure handler - one whose rule changed included, as it
  // did fail - and nothing for a success, for an output whose rule went, or for
  // a build stopped before it could finish, which says nothing of the output.
  // @pre m_mutex is held, and the inputs of a failure hold what it read.
  std::string record_outcome(const Path& output,
                             Output* declared,
                             const Command& ran,
                             const Outcome& result) {
    const bool current = declared != nullptr && declared->command == ran;
    if (Manifest::is_report(ran.action) || result.has_value()) {
      if (current) {
        declared->failure.reset();
      }
      return {};
    }
    if (declared == nullptr ||
        result.error().error == std::errc::operation_canceled) {
      return {};
    }

    Failure failure{.error = result.error().error,
                    .standard_error = result.error().standard_error,
                    .failed_input = std::nullopt,
                    .stands = false};
    // Every output it read is among its inputs, those it opened through us
    // added already.
    for (const Input& input : result.error().inputs) {
      if (const std::optional<Path> named = output_named_by(input.path);
          named.has_value() && *named != output && is_failing(*named)) {
        failure.failed_input = named;
        break;
      }
    }
    std::string report;
    append_failure(report, output, ran, failure,
                   failure.failed_input.has_value());
    if (current) {
      declared->failure = std::move(failure);
    }
    return report;
  }

  // Says that what a `status` output shows may have changed. The first such
  // change since one was last read is written at once, which announces it;
  // after that nothing is, until the next read writes what it shows then. So
  // whoever reads one hears of a change once, however many builds start and
  // finish meanwhile, and decides for themselves when to look again.
  // Best-effort: a status that cannot be written is only out of date, so this
  // never throws into the build that changed it.
  void status_changed() noexcept {
    try {
      // Noted, and announced only if nothing is, without the layout lock,
      // which every build would otherwise queue on.
      {
        const std::lock_guard lock(m_mutex);
        if (m_status_outputs.empty()) {
          return;
        }
        m_status_behind = true;
      }
      announce_status();
    } catch (...) {  // NOLINT(bugprone-empty-catch)
    }
  }

  // Writes what the `status` outputs show now, and tells the subscribers, if
  // nothing is announced and they are behind. A subscriber may read them as
  // it is told, which rearms the announcement - and changes may come
  // meanwhile, or while it found nothing to write, not announced as this one
  // was. So it goes round again until either a change is announced and not yet
  // read, or they are up to date.
  // @pre No lock of the tree's is held, as subscribers are told here.
  void announce_status() {
    while (true) {
      {
        const std::lock_guard lock(m_mutex);
        // With no `status` output left - its rule gone since the change was
        // noted - there is nothing to bring up to date.
        if (m_status_outputs.empty() || m_status_announced ||
            !m_status_behind) {
          return;
        }
        // Before telling, so a read as it is told rearms it.
        m_status_announced = true;
      }
      if (const std::function<void()> hook = take_before_status_write()) {
        hook();
      }
      std::vector<Path> written;
      {
        const LayoutLock layout(m_layout_mutex, this);
        written = write_status();
      }
      if (written.empty()) {
        // Nothing they show changed, so nothing was announced.
        const std::lock_guard lock(m_mutex);
        m_status_announced = false;
        continue;
      }
      tell_of(std::move(written));
    }
  }

  // Brings every `status` output up to date for a read of @a output,
  // unannounced - which a reader needs only if a change was announced since
  // the last read - and rearms status_changed(). Returns false, doing nothing,
  // if @a output is no longer a `status` output, its rule having changed since
  // the caller looked.
  //
  // One opened by a subscriber told of a change to some other output - while
  // a layout lock is held, this tree's or another's - is served as it is if
  // this tree's lock is held, so the subscriber never waits on it, and the
  // next read brings it up to date. One told of a change to a `status`
  // output holds no lock, so is served as any other.
  bool read_status(const Path& output) {
    const auto is_status = [&] {
      const Output* const declared = find_output(output);
      return declared != nullptr &&
             declared->command.action == Manifest::Action::Status;
    };
    std::optional<LayoutLock> layout;
    if (t_layout_holder == nullptr) {
      layout.emplace(m_layout_mutex, this);
    } else if (t_layout_holder != this) {
      layout.emplace(m_layout_mutex, this, std::try_to_lock);
    }
    if (!layout.has_value() || !layout->held()) {
      const std::lock_guard lock(m_mutex);
      return is_status();
    }
    bool behind = false;
    {
      const std::lock_guard lock(m_mutex);
      if (!is_status()) {
        return false;
      }
      m_status_announced = false;
      behind = m_status_behind;
    }
    if (behind) {
      // Not announced: this reader is about to read it.
      static_cast<void>(write_status());
    }
    return true;
  }

  // Rewrites every `status` output with what it shows now - which m_structure
  // does not announce - leaving be one that already holds it, and returns
  // those it wrote.
  // @pre m_layout_mutex is held.
  [[nodiscard]] std::vector<Path> write_status() {
    std::vector<Path> outputs;
    std::string report;
    {
      const std::lock_guard lock(m_mutex);
      // Up to date either way, so nothing waits on it.
      m_status_behind = false;
      if (m_status_outputs.empty()) {
        return {};
      }
      report = status_report_locked();
    }
    for (const Path& output : m_status_outputs) {
      if (const std::expected<std::string, std::error_code> current =
              DirectoryTreeUtil::wait_read(
                  DirectoryTreeUtil::read_whole(m_structure, output));
          !current.has_value() || *current != report) {
        outputs.push_back(output);
      }
    }
    if (outputs.empty()) {
      return {};
    }
    // Outside m_mutex, as write_file notifies m_structure's subscribers.
    const auto now = std::chrono::file_clock::now();
    for (const Path& output : outputs) {
      m_structure.write_file(output, report, now);
    }
    return outputs;
  }

  // The stamp of @a input, a path with nothing at it, or a directory listing
  // @a entries - or nothing if those could not be had.
  static std::optional<BuildCache::Input> stamp_listing_or_missing(
      const Path& input,
      const std::expected<std::vector<TreeEntry>, std::error_code>& entries) {
    if (entries.has_value()) {
      return BuildCache::Input{.path = input,
                               .kind = BuildCache::Input::Kind::listing,
                               .hash = BuildCache::hash_entries(*entries)};
    }
    if (is_missing(entries.error())) {
      return BuildCache::Input{.path = input,
                               .kind = BuildCache::Input::Kind::missing};
    }
    return std::nullopt;
  }

  // The stamp of a directory at @a input that was only looked at.
  static BuildCache::Input stamp_directory(Path input) {
    return BuildCache::Input{.path = std::move(input),
                             .kind = BuildCache::Input::Kind::directory};
  }

  // Whether @a stamp is of a directory that was listed.
  static bool stamps_listing(const BuildCache::Input& stamp) {
    return stamp.kind == BuildCache::Input::Kind::listing;
  }

  // The stamp of whatever is at the source path @a path now - a file's mtime
  // and size, standing in for its content; a directory's entries, if
  // @a listed, or else that a directory is there; or that nothing is there -
  // or nothing if it cannot be had.
  [[nodiscard]] std::optional<BuildCache::Input> stamp_source(
      const Path& path,
      bool listed) const {
    const std::expected<EntryInfo, std::error_code> info =
        DirectoryTreeUtil::status(m_source, path);
    if (info.has_value()) {
      if (const auto* const file = std::get_if<FileInfo>(&*info)) {
        return BuildCache::Input{.path = path,
                                 .kind = BuildCache::Input::Kind::file,
                                 .mtime = BuildCache::raw_mtime(file->mtime),
                                 .size = static_cast<std::int64_t>(file->size)};
      }
      return listed ? stamp_listing_or_missing(
                          path, DirectoryTreeUtil::ls(m_source, path))
                    : stamp_directory(path);
    }
    return stamp_listing_or_missing(path, std::unexpected(info.error()));
  }

  // The stamp of whatever is at the output path @a input (`@/` and the path)
  // in m_structure now: a directory's entries, if @a listed, or else that a
  // directory is there; that nothing is there; or, given @a hash - the hash
  // of the output's content, if it has one - a file. Nothing if it is a file
  // with no hash, or if it cannot be had.
  [[nodiscard]] std::optional<BuildCache::Input>
  stamp_output(const Path& input, const std::string* hash, bool listed) const {
    const std::optional<Path> output = output_named_by(input);
    if (!output.has_value()) {
      return std::nullopt;
    }
    const std::expected<EntryInfo, std::error_code> info =
        m_structure.status_sync(*output);
    if (!info.has_value()) {
      return stamp_listing_or_missing(input, std::unexpected(info.error()));
    }
    if (std::holds_alternative<DirectoryInfo>(*info)) {
      return listed
                 ? stamp_listing_or_missing(input, m_structure.ls_sync(*output))
                 : stamp_directory(input);
    }
    if (hash == nullptr) {
      return std::nullopt;
    }
    return BuildCache::Input{
        .path = input, .kind = BuildCache::Input::Kind::output, .hash = *hash};
  }

  // The output @a input names, if it names one - or a directory of them -
  // rather than a source path: `@` for the root of the outputs, or `@/` and
  // the path.
  static std::optional<Path> output_named_by(const Path& input) {
    if (!input.is_within(output_root())) {
      return std::nullopt;
    }
    return input.relative_to(output_root());
  }

  // The hash of what is served at the output path @a path - an output, or a
  // file in a directory output - or null if it has none.
  // @pre m_mutex is held.
  [[nodiscard]] const std::string* served_hash(const Path& path) const {
    if (const Output* const output = find_output(path)) {
      return output->hash.empty() ? nullptr : &output->hash;
    }
    const std::optional<Path> directory = directory_output_of(path);
    if (!directory.has_value()) {
      return nullptr;
    }
    const Snapshot* const served = m_outputs.at(*directory).served();
    if (served == nullptr) {
      return nullptr;
    }
    const auto file = served->files.find(path);
    return file == served->files.end() || file->second.hash.empty()
               ? nullptr
               : &file->second.hash;
  }

  // Whether nothing has invalidated @a output since the build @a keep describes
  // started.
  // @pre m_mutex is held.
  [[nodiscard]] bool is_current(const Path& output, const Keep& keep) const {
    const Output* const declared = find_output(output);
    return declared != nullptr && declared->generation == keep.generation;
  }

  // Keeps @a output's build, @a built, in the cache - handing it the file the
  // runner left, if there is one. If something invalidated it since it
  // started, this leaves the cache alone, as whatever did so drops the
  // output's record itself, and may since have been followed by a newer build
  // whose record this must not touch. If an input it read cannot be stamped,
  // the output is left with no record.
  void keep_in_cache(const Path& output, Built& built, const Keep& keep) {
    std::vector<BuildCache::Input> stamps;
    // The hash of each output it read that has one, as served.
    std::unordered_map<Path, std::string> hashes;
    bool keepable = true;
    {
      const std::lock_guard lock(m_mutex);
      if (!is_current(output, keep)) {
        return;
      }
      for (const Input& input : keep.inputs) {
        if (const std::optional<Path> read = output_named_by(input.path)) {
          if (const std::string* const hash = served_hash(*read)) {
            hashes.emplace(input.path, *hash);
          }
        }
      }
    }
    // Stamped outside both locks, as a source stamp reaches the disk and an
    // output's reaches m_structure, so that builds finishing together do not
    // queue behind each other's inputs. A change landing after the stamp
    // invalidates the output: either that is seen below, or its record is
    // dropped once this one is in place.
    for (const Input& input : keep.inputs) {
      if (!keepable) {
        break;
      }
      std::optional<BuildCache::Input> stamp;
      if (output_named_by(input.path).has_value()) {
        const auto hash = hashes.find(input.path);
        stamp = stamp_output(input.path,
                             hash == hashes.end() ? nullptr : &hash->second,
                             input.listed);
      } else {
        stamp = stamp_source(input.path, input.listed);
      }
      keepable = stamp.has_value();
      if (keepable) {
        stamps.push_back(std::move(*stamp));
      }
    }

    const std::lock_guard cache_lock(m_cache_mutex);
    {
      const std::lock_guard lock(m_mutex);
      if (!is_current(output, keep)) {
        return;
      }
    }
    // Best-effort: a build the cache cannot keep is just built again next run.
    try {
      if (keepable && built.snapshot.has_value()) {
        std::vector<BuildCache::Entry> entries;
        std::vector<const OpenedFile*> contents;
        for (const Path& path : built.snapshot->directories) {
          entries.push_back(
              BuildCache::Entry{.path = path.relative_to(output)});
          contents.push_back(nullptr);
        }
        for (const auto& [path, file] : built.snapshot->files) {
          entries.push_back(BuildCache::Entry{
              .path = path.relative_to(output),
              .hash = file.hash,
              .mtime = file.served.mtime,
              .written = file.written,
              .written_size = static_cast<std::int64_t>(file.written_size)});
          contents.push_back(file.file.get());
        }
        m_cache->store_directory(keep.command, entries, contents, keep.mtime,
                                 stamps);
      } else if (keepable && !built.scratch.empty()) {
        m_cache->store_file(keep.command, built.scratch.release(), built.hash,
                            keep.mtime, stamps);
      } else if (keepable) {
        // A copy of an output, whose content is in the cache already unless
        // that output was not kept, or is not yet - or bytes a runner gave.
        m_cache->store_content(keep.command, *built.file, built.hash,
                               keep.mtime, stamps);
      } else {
        m_cache->forget(std::span(&output, 1));
      }
    } catch (...) {  // NOLINT(bugprone-empty-catch)
    }
  }

  // Drops the cache's records of @a outputs.
  void forget_in_cache(const std::vector<Path>& outputs) {
    if (m_cache == nullptr || outputs.empty()) {
      return;
    }
    const std::lock_guard cache_lock(m_cache_mutex);
    // Best-effort, as for keep_in_cache. A record left behind holds stamps
    // that no longer match, so the next run still finds it stale.
    try {
      m_cache->forget(outputs);
    } catch (...) {  // NOLINT(bugprone-empty-catch)
    }
  }

  // What restoring from the cache reads, kept from one pass to the next.
  struct RestoreReads {
    // A file of the cache's whose content is what it should be, or no file if
    // it is not.
    struct Kept {
      std::shared_ptr<const OpenedFile> file;
      std::size_t size = 0;
    };

    std::vector<BuildCache::Record> records;

    // The stamps of source paths, as stamp_source() gives them: those listed,
    // and those not.
    std::unordered_map<Path, std::optional<BuildCache::Input>> listed;
    std::unordered_map<Path, std::optional<BuildCache::Input>> unlisted;

    // By the hash of its content.
    std::unordered_map<std::string, Kept> kept;
  };

  // What the source input @a input would be stamped as now, by @a reads if it
  // has been read already.
  [[nodiscard]] std::optional<BuildCache::Input> stamp_again(
      const BuildCache::Input& input,
      const RestoreReads& reads) const {
    const bool listed = stamps_listing(input);
    const auto& stamps = listed ? reads.listed : reads.unlisted;
    const auto stamp = stamps.find(input.path);
    return stamp != stamps.end() ? stamp->second
                                 : stamp_source(input.path, listed);
  }

  // The cache's file of the content with @a hash, checked to be that.
  [[nodiscard]] RestoreReads::Kept open_kept(const std::string& hash) const {
    std::expected<std::shared_ptr<const OpenedFile>, std::error_code> file =
        m_cache->open(hash);
    if (!file.has_value()) {
      return {};
    }
    const std::expected<FileInfo, std::error_code> info = (*file)->stat();
    if (!info.has_value()) {
      return {};
    }
    return {.file = std::move(*file), .size = info->size};
  }

  // As open_kept(), by @a reads if it has been read already.
  [[nodiscard]] RestoreReads::Kept open_kept(const std::string& hash,
                                             const RestoreReads& reads) const {
    const auto kept = reads.kept.find(hash);
    return kept != reads.kept.end() ? kept->second : open_kept(hash);
  }

  // Reads into @a reads, several at once, what checking its records against
  // @a commands is going to: every source file they read, then the content of
  // each whose source files are as they were.
  void read_ahead(RestoreReads& reads,
                  const std::unordered_map<Path, Command>& commands) const {
    std::vector<const BuildCache::Record*> records;
    std::vector<
        std::pair<const BuildCache::Input*, std::optional<BuildCache::Input>*>>
        stamps;
    for (const BuildCache::Record& record : reads.records) {
      const auto command = commands.find(record.command.output);
      if (command == commands.end() || record.command != command->second) {
        continue;
      }
      records.push_back(&record);
      for (const BuildCache::Input& input : record.inputs) {
        if (output_named_by(input.path).has_value()) {
          continue;
        }
        auto& known = stamps_listing(input) ? reads.listed : reads.unlisted;
        if (const auto [stamp, added] = known.try_emplace(input.path); added) {
          stamps.emplace_back(&input, &stamp->second);
        }
      }
    }
    for_each_index(stamps.size(), [&](std::size_t i) {
      const auto& [input, stamp] = stamps[i];
      *stamp = stamp_source(input->path, stamps_listing(*input));
    });

    std::vector<std::pair<const std::string, RestoreReads::Kept>*> kept;
    const auto want = [&](const std::string& hash) {
      if (const auto [it, added] = reads.kept.try_emplace(hash); added) {
        kept.push_back(&*it);
      }
    };
    for (const BuildCache::Record* const record : records) {
      if (std::ranges::any_of(
              record->inputs, [&](const BuildCache::Input& input) {
                return !output_named_by(input.path).has_value() &&
                       stamp_again(input, reads) != input;
              })) {
        continue;
      }
      if (!record->command.directory_output) {
        want(record->hash);
        continue;
      }
      for (const BuildCache::Entry& entry : record->entries) {
        if (!entry.hash.empty()) {
          want(entry.hash);
        }
      }
    }
    for_each_index(kept.size(), [&](std::size_t i) {
      kept[i]->second = open_kept(kept[i]->first);
    });
  }

  // What restore_from_cache works out as it goes.
  struct Restoring {
    const RestoreReads* reads = nullptr;
    // Every record, by the output it is of.
    std::unordered_map<Path, const BuildCache::Record*> records;
    // The rules in force.
    std::unordered_map<Path, Command> commands;
    // Whether each output's record holds, worked out once each.
    enum class Check : std::uint8_t { checking, holds, stale };
    std::unordered_map<Path, Check> checked;
    // The content of every output whose record holds, opened, and its size -
    // or, for a directory output, what it holds.
    std::unordered_map<
        Path,
        std::pair<std::shared_ptr<const OpenedFile>, std::size_t>>
        contents;
    std::unordered_map<Path, Snapshot> snapshots;
  };

  // The directory output in @a restoring that @a path - an output path - is,
  // or lies within, and the path within it (empty for itself), if there is
  // one.
  std::optional<Path> within_directory_output(
      const Path& path,
      const Restoring& restoring) const {
    for (Path output = path; !output.empty(); output = output.parent()) {
      if (const auto command = restoring.commands.find(output);
          command != restoring.commands.end() &&
          command->second.directory_output) {
        return output;
      }
    }
    return std::nullopt;
  }

  // What stamp_output would take of @a input once @a snapshot is served as
  // the directory output it lies within, at @a relative in it.
  BuildCache::Input stamp_in_snapshot(const BuildCache::Input& input,
                                      const Snapshot& snapshot,
                                      const Path& directory,
                                      const Path& path_read) const {
    if (const auto file = snapshot.files.find(path_read);
        file != snapshot.files.end()) {
      return BuildCache::Input{.path = input.path,
                               .kind = BuildCache::Input::Kind::output,
                               .hash = file->second.hash};
    }
    if (path_read != directory && !snapshot.directories.contains(path_read)) {
      return BuildCache::Input{.path = input.path,
                               .kind = BuildCache::Input::Kind::missing};
    }
    if (!stamps_listing(input)) {
      return stamp_directory(input.path);
    }
    std::vector<TreeEntry> entries;
    for (const Path& path : snapshot.directories) {
      if (path.parent() == path_read) {
        entries.push_back(TreeEntry{.path = path, .info = DirectoryInfo{}});
      }
    }
    for (const auto& [path, file] : snapshot.files) {
      if (path.parent() == path_read) {
        entries.push_back(TreeEntry{.path = path, .info = FileInfo{}});
      }
    }
    return BuildCache::Input{.path = input.path,
                             .kind = BuildCache::Input::Kind::listing,
                             .hash = BuildCache::hash_entries(entries)};
  }

  // What the directory output @a record is of held when it was built, its
  // content opened from the cache - or nothing if any of that is missing.
  [[nodiscard]] std::optional<Snapshot> restored_snapshot(
      const Path& output,
      const BuildCache::Record& record,
      const RestoreReads& reads) const {
    Snapshot snapshot{.files = {}, .directories = {}, .taken = record.mtime};
    for (const BuildCache::Entry& entry : record.entries) {
      const Path path = output / entry.path;
      if (entry.hash.empty()) {
        snapshot.directories.insert(path);
        continue;
      }
      RestoreReads::Kept kept = open_kept(entry.hash, reads);
      if (kept.file == nullptr) {
        return std::nullopt;
      }
      snapshot.files.emplace(
          path,
          SnapshotFile{
              .written = entry.written,
              .written_size = static_cast<std::uintmax_t>(entry.written_size),
              .file = std::move(kept.file),
              .served = FileInfo{.size = kept.size, .mtime = entry.mtime},
              .hash = entry.hash,
              // As take_snapshot worked it out when this was taken.
              .racy = entry.written + k_racy_window > record.mtime});
    }
    return snapshot;
  }

  // Whether @a output's record in @a restoring holds: its rule is unchanged,
  // every source file it read is stamped as it is now, every output it read
  // holds too with the content it read, and its own content is intact. An
  // output on a cycle finds its own record does not.
  // NOLINTNEXTLINE(misc-no-recursion): through what it read; `checked` ends it
  bool record_holds(const Path& output, Restoring& restoring) {
    using Check = Restoring::Check;
    if (const auto it = restoring.checked.find(output);
        it != restoring.checked.end()) {
      return it->second == Check::holds;
    }
    restoring.checked.emplace(output, Check::checking);
    const bool holds = check_record(output, restoring);
    restoring.checked.insert_or_assign(output,
                                       holds ? Check::holds : Check::stale);
    return holds;
  }

  // Works out, once, what record_holds says of @a output, keeping its
  // content in @a restoring if so.
  // NOLINTNEXTLINE(misc-no-recursion): see record_holds
  bool check_record(const Path& output, Restoring& restoring) {
    const auto record = restoring.records.find(output);
    const auto command = restoring.commands.find(output);
    if (record == restoring.records.end() ||
        command == restoring.commands.end() ||
        Manifest::is_report(command->second.action) ||
        record->second->command != command->second) {
      return false;
    }
    for (const BuildCache::Input& input : record->second->inputs) {
      if (const std::optional<Path> read = output_named_by(input.path)) {
        // Whatever is in a directory output is as it was, once that holds -
        // as nothing is served in it yet, its record says what will be.
        if (const auto within = within_directory_output(*read, restoring)) {
          const Path& directory = *within;
          if (!record_holds(directory, restoring) ||
              stamp_in_snapshot(input, restoring.snapshots.at(directory),
                                directory, *read) != input) {
            return false;
          }
          continue;
        }
        // An output holds, with the content that was read; a directory of
        // outputs, or nothing, is as it was.
        if (input.kind == BuildCache::Input::Kind::output) {
          if (!record_holds(*read, restoring) ||
              restoring.records.at(*read)->hash != input.hash) {
            return false;
          }
        } else if (stamp_output(input.path, nullptr, stamps_listing(input)) !=
                   input) {
          return false;
        }
      } else if (stamp_again(input, *restoring.reads) != input) {
        return false;
      }
    }
    if (command->second.directory_output) {
      std::optional<Snapshot> snapshot =
          restored_snapshot(output, *record->second, *restoring.reads);
      if (!snapshot.has_value()) {
        return false;
      }
      restoring.snapshots.emplace(output, std::move(*snapshot));
      return true;
    }
    RestoreReads::Kept kept = open_kept(record->second->hash, *restoring.reads);
    if (kept.file == nullptr) {
      return false;
    }
    restoring.contents.emplace(output,
                               std::pair(std::move(kept.file), kept.size));
    return true;
  }

  // Serves every output whose cached build still holds as built, and - if
  // @a final - drops every other record: until then a record may yet be of an
  // output a generated manifest restored since declares. Called from the
  // constructor, with source changes held off.
  // Keeps, unserved, what each directory output still declared but not
  // restored - its record in @a records does not hold, by @a restoring - held
  // when it was last built, so its next build can tell which files it left
  // as they were. Called before those records, and the content only they
  // name, are dropped: what is opened here reads on regardless.
  void keep_baselines(const std::vector<BuildCache::Record>& records,
                      const Restoring& restoring) {
    std::unordered_map<Path, Snapshot> baselines;
    for (const BuildCache::Record& record : records) {
      const Path output = record.command.output;
      const auto command = restoring.commands.find(output);
      if (!record.command.directory_output ||
          restoring.snapshots.contains(output) ||
          command == restoring.commands.end() ||
          !command->second.directory_output) {
        continue;
      }
      if (std::optional<Snapshot> snapshot =
              restored_snapshot(output, record, *restoring.reads)) {
        baselines.emplace(output, std::move(*snapshot));
      }
    }
    const std::lock_guard lock(m_mutex);
    for (auto& [output, snapshot] : baselines) {
      if (Output* const declared = find_output(output);
          declared != nullptr && !declared->serves_snapshot) {
        declared->snapshot = std::move(snapshot);
      }
    }
  }

  void restore_from_cache(RestoreReads& reads, bool final) {
    const std::vector<BuildCache::Record>& records = reads.records;
    Restoring restoring;
    restoring.reads = &reads;
    for (const BuildCache::Record& record : records) {
      restoring.records.emplace(record.command.output, &record);
    }
    {
      const std::lock_guard lock(m_mutex);
      for (const auto& [output, declared] : m_outputs) {
        restoring.commands.emplace(output, declared.command);
      }
    }
    read_ahead(reads, restoring.commands);

    std::vector<Path> dropped;
    {
      const LayoutLock layout(m_layout_mutex, this);
      for (const BuildCache::Record& record : records) {
        const Path output = record.command.output;
        if (!record_holds(output, restoring)) {
          if (final) {
            dropped.push_back(output);
          }
          continue;
        }
        if (const std::lock_guard lock(m_mutex); !m_outputs.at(output).stale) {
          continue;  // restored by an earlier pass
        }
        // Its placeholder is already in place, so its directories are too.
        // Served from the cache's own files, which are never rewritten.
        if (record.command.directory_output) {
          publish_snapshot(output, restoring.snapshots.at(output));
        } else {
          const auto& [file, size] = restoring.contents.at(output);
          m_structure.write_file(output, file,
                                 FileInfo{.size = size, .mtime = record.mtime});
        }
        const std::lock_guard lock(m_mutex);
        Output& declared = m_outputs.at(output);
        declared.stale = false;
        if (!record.command.directory_output) {
          declared.hash = record.hash;
        }
        std::vector<Input> inputs;
        inputs.reserve(record.inputs.size());
        for (const BuildCache::Input& input : record.inputs) {
          inputs.emplace_back(input.path, stamps_listing(input));
        }
        m_dependencies.replace(output, inputs);
      }
    }
    if (!final) {
      return;
    }
    keep_baselines(records, restoring);
    // Closed, but for what is served, before any is removed.
    reads.kept.clear();
    try {
      m_cache->forget(dropped);
      m_cache->collect_garbage();
    } catch (...) {  // NOLINT(bugprone-empty-catch): best-effort, as above
    }
  }

  // Whether a generated manifest not in @a imported can now be read, adding
  // each such one to it.
  bool restored_generated(std::unordered_set<Path>& imported) {
    const std::vector<Path> outputs = [this] {
      const std::lock_guard lock(m_mutex);
      return m_generated | std::views::keys | std::ranges::to<std::vector>();
    }();
    bool any = false;
    for (const Path& output : outputs) {
      if (!imported.contains(output) && read_generated(output).has_value()) {
        imported.insert(output);
        any = true;
      }
    }
    return any;
  }

  // Adds to @a into every output that depends on something @a diff changes, as
  // note_change() has it, by what @a dependencies says each read.
  static void add_affected(std::vector<Path>& into,
                           const DependencyIndex& dependencies,
                           const DirectoryTreeDiff& diff) {
    for (const Path& path : diff.changed_paths) {
      dependencies.add_readers(into, path, false);
    }
    // A change to a directory's entries leaves the rest of it alone.
    for (const Path& path : diff.changed_listings) {
      dependencies.add_readers(into, path, true);
    }
    for (const Path& path : diff.changed_subtrees) {
      dependencies.add_subtree_readers(into, path);
    }
  }

  // Adds to @a into every output known to depend on something @a diff changes,
  // whose paths are as inputs name them: source paths, or `@/` and an output -
  // and keeps it for the builds under way, whose inputs are not known yet.
  // @pre m_mutex is held.
  void note_change(std::vector<Path>& into, const DirectoryTreeDiff& diff) {
    if (!m_active_builds.empty()) {
      DirectoryTreeDiff& changes = m_recent_changes[m_moment];
      changes.changed_paths.insert(diff.changed_paths.begin(),
                                   diff.changed_paths.end());
      changes.changed_listings.insert(diff.changed_listings.begin(),
                                      diff.changed_listings.end());
      changes.changed_subtrees.insert(diff.changed_subtrees.begin(),
                                      diff.changed_subtrees.end());
    }
    add_affected(into, m_dependencies, diff);
  }

  // Whether any of @a inputs, as the build of @a output read them, has changed
  // at @a moment or since. @pre m_mutex is held, and that build is under way.
  [[nodiscard]] bool changed_since(std::uint64_t moment,
                                   const Path& output,
                                   const std::vector<Input>& inputs) const {
    auto changes = m_recent_changes.lower_bound(moment);
    if (changes == m_recent_changes.end()) {
      return false;
    }
    DependencyIndex read;
    read.replace(output, inputs);
    std::vector<Path> affected;
    for (; affected.empty() && changes != m_recent_changes.end(); ++changes) {
      add_affected(affected, read, changes->second);
    }
    return !affected.empty();
  }

  // Whether @a build, that of @a declared at @a output, ended having seen
  // something that is no longer so: an output it looked up and never opened
  // that has been built since, or - which marks @a declared as unsettled - one
  // of @a inputs, which it read from the source, or of what it read through
  // us. @pre m_mutex is held.
  [[nodiscard]] bool ended_out_of_date(const Path& output,
                                       Output& declared,
                                       const ActiveBuild& build,
                                       const std::vector<Input>& inputs) const {
    if (changed_since(build.began, output, inputs) ||
        std::ranges::any_of(build.reads, [&](const auto& entry) {
          const auto& [path, read] = entry;
          return changed_since(read.since, output, {Input(path, read.listed)});
        })) {
      if (!declared.unsettled.has_value()) {
        declared.unsettled = Unsettled{};
      }
      return true;
    }
    return !build.saw_replaced.empty();
  }

  // Drops the changes that landed before every build under way was claimed.
  // @pre m_mutex is held.
  void drop_recent_changes() {
    std::uint64_t oldest = m_moment + 1;
    for (const ActiveBuild& build : m_active_builds | std::views::values) {
      oldest = std::min(oldest, build.began);
    }
    m_recent_changes.erase(m_recent_changes.begin(),
                           m_recent_changes.lower_bound(oldest));
  }

  // Whether @a diff changes which files a pattern could match: the entries
  // of a directory it matches in or one on the way there, or that directory
  // coming or going, alone or beneath something that did.
  [[nodiscard]] bool changes_pattern_directory(
      const DirectoryTreeDiff& diff) const {
    return m_pattern_directories.changed_by(diff);
  }

  // Adds to @a inputs, those @a output's build read, the outputs it opened,
  // looked up or listed through us, which tracing does not see - whether it
  // built or failed. @pre m_mutex is held, and the build's reads are still
  // in m_active_builds.
  void add_reads(const Path& output, std::vector<Input>& inputs) const {
    if (const auto active = m_active_builds.find(output);
        active != m_active_builds.end()) {
      for (const auto& [path, read] : active->second.reads) {
        inputs.emplace_back(path, read.listed);
      }
      merge_inputs(inputs);
    }
  }

  // Records what the build of @a declared, the output at @a output, read as
  // its inputs, adding to those in @a result what it read through us.
  // @pre As add_reads().
  void record_inputs(const Path& output,
                     const Output& declared,
                     Outcome& result) {
    if (result.has_value()) {
      add_reads(output, result->inputs);
      // Unless its rule now makes it a directory where it was a file, or the
      // other way about, when what was built is dropped.
      if (declared.command.directory_output == result->snapshot.has_value()) {
        m_dependencies.replace(output, result->inputs);
      }
      return;
    }
    // A failure that read nothing - one stopped, or that never got to run its
    // command - says nothing of what the output depends on, so keeps the
    // dependencies it had.
    add_reads(output, result.error().inputs);
    if (!result.error().inputs.empty()) {
      m_dependencies.replace(output, result.error().inputs);
    }
  }

  // Rereads the manifest and applies its rules, or reports why it cannot and
  // keeps serving the current ones. @pre The gate is held.
  // NOLINTNEXTLINE(misc-no-recursion): see reload_after_build.
  void reload_manifest() {
    accept_manifest(load_manifest(
        m_source, [this](const Path& output) { return read_generated(output); },
        m_generated_texts));
  }

  // Applies the rules of @a loaded, or reports why it has none and keeps
  // serving the current ones - and reports any generated manifest it passed
  // over either way. @pre The gate is held.
  // NOLINTNEXTLINE(misc-no-recursion): see reload_after_build.
  void accept_manifest(LoadedManifest loaded) {
    auto rules = std::move(loaded.rules);
    const std::vector<LoadedManifest::Generated> generated =
        std::move(loaded.generated);
    std::unordered_map<Path, std::string> texts =
        std::move(loaded.generated_texts);
    const std::string passed_over = std::move(loaded.generated_problems);
    watch_manifest(std::move(loaded));
    const std::string problems =
        rules.has_value() ? passed_over : rules.error();
    bool problems_changed = false;
    {
      const std::lock_guard lock(m_mutex);
      problems_changed = problems != m_manifest_problems;
      m_manifest_problems = problems;
    }
    if (problems_changed) {
      status_changed();
    }
    if (!problems.empty() && m_on_manifest_error) {
      m_on_manifest_error(problems);
    }
    if (!rules.has_value()) {
      return;
    }
    // Before the outputs they declare appear, so nothing looks at those
    // without waiting for the manifest that does. Each is always rebuilt as
    // soon as anything it reads changes, so its rules follow.
    {
      std::map<Path, std::set<Path>> imported;
      for (const LoadedManifest::Generated& one : generated) {
        imported[one.output].insert(one.prefix);
      }
      const std::lock_guard lock(m_mutex);
      m_generated = std::move(imported);
    }
    m_generated_texts = std::move(texts);
    set_rules(std::move(*rules));
  }

  // The text of the generated manifest @a output, if it is up to date and its
  // last build succeeded.
  [[nodiscard]] std::optional<std::string> read_generated(const Path& output) {
    {
      const std::lock_guard lock(m_mutex);
      const Output* const declared = find_output(output);
      if (declared == nullptr || declared->stale ||
          declared->failure.has_value() || m_active_builds.contains(output)) {
        return std::nullopt;
      }
    }
    std::expected<std::string, std::error_code> text =
        DirectoryTreeUtil::wait_read(
            DirectoryTreeUtil::read_whole(m_structure, output));
    if (!text.has_value()) {
      return std::nullopt;
    }
    return std::move(*text);
  }

  // Reloads the manifest, as @a output - a generated manifest - was just
  // built: at once, waiting for the gate if another thread holds it, or
  // else once the work under way on this thread is done. Applying the rules may
  // start a build that finishes here, on this thread, and comes back to this -
  // but then with the gate busy, so it only asks for a reload once the reload
  // under way is done, and ends. NOLINTNEXTLINE(misc-no-recursion): as above
  void reload_after_build(const Path& output) {
    {
      const std::lock_guard lock(m_mutex);
      if (!m_generated.contains(output)) {
        return;
      }
    }
    const std::lock_guard lock(m_gate->mutex);
    if (!m_gate->open) {
      return;
    }
    if (m_gate->busy) {
      m_reload_pending = true;
      return;
    }
    const ScopeGuard working = m_gate->work();
    reload_manifest();
    run_pending_reloads();
  }

  // Reloads the manifest for each generated manifest built while the gate was
  // held, until none was. @pre The gate is held.
  // NOLINTNEXTLINE(misc-no-recursion): see reload_after_build.
  void run_pending_reloads() {
    while (std::exchange(m_reload_pending, false)) {
      reload_manifest();
    }
  }

  // Watches what @a loaded was read from for changes - whether or not it
  // could be read, so fixing it is seen.
  void watch_manifest(LoadedManifest loaded) {
    m_manifest_files = std::move(loaded.files);
    m_import_directories = std::move(loaded.directories);
  }

  // Whether @a diff may change the manifest: one of its files, or which files
  // a pattern import matches.
  [[nodiscard]] bool changes_manifest(const DirectoryTreeDiff& diff) const {
    return std::ranges::any_of(
               m_manifest_files,
               [&](const Path& file) { return diff.changes(file); }) ||
           m_import_directories.changed_by(diff);
  }

  // Takes @a rules as the manifest's and declares the outputs they stand for.
  // NOLINTNEXTLINE(misc-no-recursion): see reload_after_build.
  void set_rules(std::vector<Manifest::Rule> rules) {
    m_rules = std::move(rules);
    m_pattern_directories = {};
    for (const Manifest::Rule& rule : m_rules) {
      if (rule.is_pattern() && !rule.pattern->over_outputs) {
        m_pattern_directories.add(rule.pattern->directory,
                                  rule.pattern->recursive);
      }
    }
    apply_rules(expand_rules(m_source, m_rules));
  }

  // The directories generated manifests fill that can be there whatever else
  // is: not the root, which always is, nor one where a file is declared, on
  // the way to it or in its place, nor one in a directory output, or that is
  // one, as that says what is there.
  // @pre m_mutex is held.
  [[nodiscard]] std::set<Path> generated_directories() const {
    std::set<Path> found;
    for (const auto& [output, directories] : m_generated) {
      for (const Path& directory : directories) {
        bool vacant = !directory.empty();
        for (Path at = directory; vacant && !at.empty(); at = at.parent()) {
          vacant = !m_outputs.contains(at) && !m_conflicts.contains(at);
        }
        if (vacant) {
          found.insert(directory);
        }
      }
    }
    return found;
  }

  // Brings the declared outputs in line with @a expansion: a new rule's output
  // appears unbuilt, a removed rule's output disappears, and an output whose
  // command changed goes stale (rebuilt unasked as rebuilds_unasked() says).
  // Outputs whose command is unchanged keep their built content, unless they
  // read one that was added, removed or changed - but one now to be built
  // without being opened, that was not before, is built if it is out of date.
  //
  // A path that more than one rule claims is shown, with its placeholder, but
  // has no command: it is removed as an output, if it was one, and added again
  // once only one rule claims it.
  //
  // The directories generated manifests fill come and go with their imports.
  // NOLINTNEXTLINE(misc-no-recursion): see reload_after_build.
  void apply_rules(Expansion expansion) {
    const std::map<Path, Expansion::Declaration>& declarations =
        expansion.declarations;
    std::vector<Path> removed;
    std::vector<Path> added;
    std::vector<Path> changed;
    // Outputs whose command is unchanged, but that are now to be built without
    // being opened.
    std::vector<Path> now_always_built;
    // Paths that more than one rule claims now, but did not before; and those
    // that more than one did, but none does now.
    std::vector<Path> now_conflicting;
    std::vector<Path> unclaimed;
    // Each conflict that is new, or claimed by different rules than before,
    // as append_conflict() gives it, for the failure handler.
    std::vector<std::string> conflict_reports;
    // Outputs that were not `status` outputs before, but are now.
    std::vector<Path> now_status;
    // Directories of outputs that may come or go with the outputs that do,
    // mapped to whether each was there before; then only those that did.
    std::unordered_map<Path, bool> directories;
    // Those generated manifests fill, as they were and as they are now.
    std::set<Path> generated_before;
    std::set<Path> generated;
    // What a `status` output that is new shows from the start.
    std::string report;
    {
      const LayoutLock layout(m_layout_mutex, this);
      {
        const std::lock_guard lock(m_mutex);
        for (const auto& [output, declared] : m_outputs) {
          const auto declaration = declarations.find(output);
          // One that was a file but is now a directory, or the other way about,
          // is added again as what it is now.
          if (declaration == declarations.end() ||
              declaration->second.command.directory_output !=
                  declared.command.directory_output) {
            removed.push_back(output);
          }
        }
        for (const Path& output : removed) {
          Output& declared = m_outputs.at(output);
          // A build under way that saw it is not among its dependents yet.
          changed.insert(changed.end(), declared.saw_out_of_date.begin(),
                         declared.saw_out_of_date.end());
          m_dependencies.remove(output);
          m_outputs.erase(output);
        }
        for (const auto& [output, declaration] : declarations) {
          const Command& command = declaration.command;
          const auto [it, is_new] = m_outputs.try_emplace(output);
          Output& declared = it->second;
          declared.build = declaration.build;
          if (!is_new && declared.command == command) {
            const bool was_always_built =
                std::exchange(declared.always_built, is_always_built(declared));
            if (declared.always_built && !was_always_built) {
              now_always_built.push_back(output);
            }
            continue;
          }
          declared.command = command;
          declared.always_built = is_always_built(declared);
          const bool is_report = Manifest::is_report(command.action);
          if (is_new) {
            added.push_back(output);
            declared.stale = true;
            declared.generation = ++m_last_generation;
          } else {
            // A failure of what it used to run says nothing of what it runs
            // now; one that is watched rebuilds at once, showing as building.
            declared.failure.reset();
            // Nor does how often that ended out of date.
            if (declared.unsettled.has_value()) {
              declared.unsettled = Unsettled{};
            }
            if (is_report) {
              declared.hash.clear();
            }
          }
          if (command.action == Manifest::Action::Status) {
            // Built by nobody: it holds the report from now on.
            declared.stale = false;
            declared.opened = false;
            declared.unread_since.reset();
            now_status.push_back(output);
            continue;
          }
          // Invalidated below, which builds it if rebuilds_unasked() says so.
          if (!is_new || declared.always_built) {
            changed.push_back(output);
          }
        }
        for (const auto& [output, claims] : expansion.conflicts) {
          const auto before = m_conflicts.find(output);
          if (before == m_conflicts.end()) {
            now_conflicting.push_back(output);
          }
          if (before == m_conflicts.end() || before->second != claims) {
            append_conflict(conflict_reports.emplace_back(), output, claims);
          }
        }
        for (const auto& [output, claims] : m_conflicts) {
          if (!declarations.contains(output) &&
              !expansion.conflicts.contains(output)) {
            unclaimed.push_back(output);
          }
        }
        m_conflicts = std::move(expansion.conflicts);
        m_status_outputs.clear();
        m_directory_outputs.clear();
        for (const auto& [output, declaration] : declarations) {
          if (declaration.command.action == Manifest::Action::Status) {
            m_status_outputs.push_back(output);
          }
          if (declaration.command.directory_output) {
            m_directory_outputs.insert(output);
          }
        }
        if (!now_status.empty()) {
          report = status_report_locked();
        }
        generated = generated_directories();
        generated_before = std::exchange(m_generated_directories, generated);
      }

      const auto note_directories = [&](Path directory) {
        for (; !directory.empty(); directory = directory.parent()) {
          directories.try_emplace(
              directory, m_structure.status_sync(directory).has_value());
        }
      };
      for (const std::vector<Path>* outputs :
           {&removed, &added, &now_conflicting, &unclaimed}) {
        for (const Path& output : *outputs) {
          note_directories(output.parent());
        }
      }
      std::vector<Path> generated_changed;
      std::ranges::set_symmetric_difference(
          generated_before, generated, std::back_inserter(generated_changed));
      std::ranges::for_each(generated_changed, note_directories);

      // Removals first, so a new output can take the place of a directory that
      // only removed outputs occupied. A `status` output holds what it shows
      // from the start, never a placeholder. A conflict keeps its place, but
      // not what it was built as.
      for (const Path& output : removed) {
        if (!m_conflicts.contains(output)) {
          remove_with_empty_parents(m_structure, output, generated);
        }
      }
      for (const Path& output : unclaimed) {
        remove_with_empty_parents(m_structure, output, generated);
      }
      for (const Path& directory : generated_before) {
        if (generated.contains(directory)) {
          continue;
        }
        if (const auto children = m_structure.ls_sync(directory);
            children.has_value() && children->empty()) {
          remove_with_empty_parents(m_structure, directory, generated);
        }
      }
      // All of them, as one may have gone with a directory output in its place.
      for (const Path& directory : generated) {
        if (!m_structure.status_sync(directory).has_value()) {
          ensure_parent_directories(m_structure, directory);
          m_structure.make_directory(directory);
        }
      }
      for (const Path& output : added) {
        ensure_parent_directories(m_structure, output);
        // A directory output is an empty directory until it is built - and
        // looks inside it wait for that.
        if (declarations.at(output).command.directory_output) {
          if (!m_structure.status_sync(output).has_value()) {
            m_structure.make_directory(output);
          }
          continue;
        }
        m_structure.write_file(output, std::ranges::contains(now_status, output)
                                           ? std::string_view(report)
                                           : k_placeholder_content);
      }
      for (const Path& output : now_conflicting) {
        ensure_parent_directories(m_structure, output);
        m_structure.write_file(output, k_placeholder_content);
      }
      for (const Path& output : now_status) {
        if (!std::ranges::contains(added, output)) {
          m_structure.write_file(output, report);
        }
      }
      std::erase_if(directories, [&](const auto& directory) {
        return m_structure.status_sync(directory.first).has_value() ==
               directory.second;
      });
    }

    // Whatever read an output that came or went - or became a conflict, or
    // stopped being one - or became a `status` output, read something else
    // now; as did whatever looked up a directory of outputs that came or
    // went, or listed the directory such a one came or went in.
    {
      DirectoryTreeDiff outputs_changed;
      const auto came_or_went = [&](const Path& path) {
        outputs_changed.changed_subtrees.insert(as_input(path));
        outputs_changed.changed_listings.insert(as_input(path.parent()));
      };
      for (const std::vector<Path>* outputs :
           {&removed, &added, &now_conflicting, &unclaimed}) {
        std::ranges::for_each(*outputs, came_or_went);
      }
      for (const Path& output : now_status) {
        outputs_changed.changed_paths.insert(as_input(output));
      }
      for (const auto& [directory, existed] : directories) {
        came_or_went(directory);
      }
      const std::lock_guard lock(m_mutex);
      note_change(changed, outputs_changed);
    }

    forget_in_cache(removed);

    // One that was there before, and holds the report now, changed.
    std::erase_if(now_status, [&](const Path& output) {
      return std::ranges::contains(added, output);
    });
    tell_of(std::move(now_status));

    // A rule removed or changed takes its failure with it, and one under way
    // shows differently, or not at all. Nothing is announced if nothing shows
    // differently.
    status_changed();
    if (m_on_build_failure) {
      for (const std::string& conflict : conflict_reports) {
        m_on_build_failure(conflict);
      }
    }

    // Outside the layout lock, since an unasked rebuild writes its result.
    invalidate(std::move(changed));
    build_unasked(now_always_built);
  }

  // Reloads the manifest if it may have changed, or matches its patterns
  // again if the files they match may have, then collects the outputs
  // depending on whatever changed and invalidates each. Invalidation runs
  // outside the lock, since it may start an unasked rebuild.
  void on_source_change(const DirectoryTreeDiff& diff) {
    MB_TRACE_SCOPE("build", "source change", "changed",
                   diff.changed_paths.size() + diff.changed_listings.size() +
                       diff.changed_subtrees.size(),
                   "everything_dirty", diff.everything_dirty);
    std::vector<Path> affected;
    if (!diff.everything_dirty) {
      // Before any build is started below, which sees the change.
      const std::lock_guard lock(m_mutex);
      note_change(affected, diff);
    }
    if (diff.everything_dirty || changes_manifest(diff)) {
      reload_manifest();
    } else if (changes_pattern_directory(diff)) {
      apply_rules(expand_rules(m_source, m_rules));
    }

    if (diff.everything_dirty) {
      // Which inputs changed is unknown, so every output might be stale.
      const std::lock_guard lock(m_mutex);
      affected = m_outputs | std::views::keys | std::ranges::to<std::vector>();
    }
    invalidate(std::move(affected));
  }

  // Whether anything waits on @a build, or on the one to follow it. A wait only
  // starts with m_mutex held, but may end without it.
  // @pre m_mutex is held.
  [[nodiscard]] static bool is_waited_on(const ActiveBuild& build) {
    return build.waiters.use_count() > 1;
  }

  // Abandons @a build, whose output @a declared just went stale, adding its
  // attempt to @a stopping - unless nothing waits on it, nor on the build after
  // it, or k_max_abandoned_in_a_row before it were, when it finishes and is
  // rebuilt as any build gone stale is. Returns whether it is abandoned, as one
  // already abandoned is.
  // @pre m_mutex is held.
  static bool abandon_locked(
      ActiveBuild& build,
      const Output& declared,
      std::vector<BuildCoordinator::AttemptPtr>& stopping) {
    if (build.abandoned) {
      return true;
    }
    if (Manifest::is_report(declared.command.action) ||
        build.abandoned_in_a_row >= k_max_abandoned_in_a_row ||
        !is_waited_on(build)) {
      return false;
    }
    build.abandoned = true;
    ++build.abandoned_in_a_row;
    stopping.push_back(build.attempt);
    return true;
  }

  // Gives each of @a outputs that is still there a new mtime, which tells
  // subscribers it changed - and anything looking at it, by its mtime - as
  // rewriting a file would, though its content waits for its next build.
  // @pre No lock of the tree's is held, as subscribers are told here.
  void touch(const std::vector<Path>& outputs) {
    if (outputs.empty()) {
      return;
    }
    const auto now = std::chrono::file_clock::now();
    const LayoutLock layout(m_layout_mutex, this);
    // A directory output's readers read the files in it.
    std::vector<Path> paths;
    {
      const std::lock_guard lock(m_mutex);
      for (const Path& output : outputs) {
        const Output* const declared = find_output(output);
        const Snapshot* const served =
            declared == nullptr ? nullptr : declared->served();
        if (served == nullptr) {
          paths.push_back(output);
          continue;
        }
        for (const auto& [path, file] : served->files) {
          paths.push_back(path);
        }
      }
    }
    for (const Path& path : paths) {
      if (m_structure.status_sync(path).has_value()) {
        m_structure.set_mtime(path, now);
      }
    }
  }

  // Marks @a outputs stale along with everything that read them, transitively,
  // then starts the rebuilds made unasked - only once all are marked, so
  // nothing downstream is served old content meanwhile. A build under way
  // that something waits for is abandoned, as abandon_locked() says. An
  // output opened before is touched, as touch() says, if no build will
  // publish what it is now unasked - whatever reads it again then builds it -
  // or its build was abandoned, so whatever waited goes on to the next.
  // @pre No lock of the tree's is held, as subscribers are told here.
  // NOLINTNEXTLINE(misc-no-recursion): see launch_build.
  void invalidate(std::vector<Path> outputs) {
    std::vector<Path> unasked;
    std::vector<Path> touched;
    std::vector<BuildCoordinator::AttemptPtr> abandoned;
    // Outputs that read each other must not loop.
    std::unordered_set<Path> seen;
    {
      const std::lock_guard lock(m_mutex);
      while (!outputs.empty()) {
        const Path output = outputs.back();
        outputs.pop_back();
        Output* const declared = find_output(output);
        if (declared == nullptr || !seen.insert(output).second ||
            declared->command.action == Manifest::Action::Status) {
          continue;
        }
        declared->stale = true;
        if (declared->failure.has_value()) {
          declared->failure->stands = false;
        }
        declared->generation = ++m_last_generation;
        const auto active = m_active_builds.find(output);
        const bool building = active != m_active_builds.end();
        const bool abandons =
            building && abandon_locked(active->second, *declared, abandoned);
        if (abandons || !rebuilds_unasked(output, *declared)) {
          // Even one whose build goes on: it may fail, and publish nothing. Not
          // one left unread too long, as its readers were told it changed
          // when the build they left unread was published.
          if (declared->opened && !unread_too_long(*declared)) {
            touched.push_back(output);
          }
        } else if (!building) {
          // One in flight re-runs as it finishes, as it is stale.
          unasked.push_back(output);
        }
        // For a directory output, whatever read anything inside it, as what
        // changes there is not known until it is built.
        DirectoryTreeDiff change;
        (declared->command.directory_output ? change.changed_subtrees
                                            : change.changed_paths)
            .insert(as_input(output));
        std::vector<Path> readers;
        note_change(readers, change);
        for (Path& reader : readers) {
          if (Output* const reading = find_output(reader);
              reading != nullptr && declared->unsettled.has_value() &&
              !reading->unsettled.has_value()) {
            reading->unsettled = Unsettled{};
          }
          outputs.push_back(std::move(reader));
        }
      }
    }
    // Before any rebuild starts, or anyone told reads, so a record of the
    // stale content never outlives it.
    forget_in_cache({seen.begin(), seen.end()});

    // Unlocked, as stopping a build answers its own requests.
    for (const BuildCoordinator::AttemptPtr& attempt : abandoned) {
      m_coordinator->stop(attempt);
    }
    touch(touched);
    build_unasked(unasked);
  }

  // Starts the build of each of @a outputs that needs one, as start_build()
  // does. Called only from within on_source_change, whose span is what the
  // builds' arrows leave.
  // @pre No lock of the tree's is held.
  // NOLINTNEXTLINE(misc-no-recursion): see launch_build.
  void build_unasked(const std::vector<Path>& outputs) {
    const std::optional<TraceLane> origin =
        g_tracer != nullptr ? std::optional(g_tracer->here()) : std::nullopt;
    for (const Path& output : outputs) {
      start_build(output, origin);
    }
  }
};

BuildDirectoryTree::BuildDirectoryTree(const DirectoryTree& source,
                                       CommandRunner runner,
                                       ManifestErrorHandler on_manifest_error,
                                       BuildCache* cache,
                                       BuildFailureHandler on_build_failure,
                                       BuildMode mode,
                                       std::chrono::milliseconds unread_timeout)
    : m_impl(std::make_unique<Impl>(source,
                                    std::move(runner),
                                    nullptr,
                                    std::move(on_manifest_error),
                                    cache,
                                    std::move(on_build_failure),
                                    mode,
                                    unread_timeout)) {}

BuildDirectoryTree::BuildDirectoryTree(const DirectoryTree& source,
                                       CommandRunner runner,
                                       BuildCoordinator& coordinator,
                                       ManifestErrorHandler on_manifest_error,
                                       BuildCache* cache,
                                       BuildFailureHandler on_build_failure,
                                       BuildMode mode,
                                       std::chrono::milliseconds unread_timeout)
    : m_impl(std::make_unique<Impl>(source,
                                    std::move(runner),
                                    &coordinator,
                                    std::move(on_manifest_error),
                                    cache,
                                    std::move(on_build_failure),
                                    mode,
                                    unread_timeout)) {}

BuildDirectoryTree::~BuildDirectoryTree() = default;

void BuildDirectoryTreeTestUtil::before_next_status_write(
    std::function<void()> hook) {
  const std::lock_guard lock(g_status_write_hook_mutex);
  g_before_status_write = std::move(hook);
}

void BuildDirectoryTreeTestUtil::before_next_publish(
    std::function<void()> hook) {
  const std::lock_guard lock(g_status_write_hook_mutex);
  g_before_publish = std::move(hook);
}

bool BuildDirectoryTree::needs_lookup(const Path& prefix,
                                      const OpenContext& context) const {
  return m_impl->needs_lookup(prefix, context);
}

StatusSender BuildDirectoryTree::status(Path path,
                                        const OpenContext& context) const {
  return m_impl->status(path, context);
}

ListSender BuildDirectoryTree::ls(Path path, const OpenContext& context) const {
  return m_impl->ls(path, context);
}

std::expected<EntryInfo, std::error_code> BuildDirectoryTree::status_sync(
    const Path& path,
    const OpenContext& context) const {
  return m_impl->status_sync(path, context);
}

std::expected<std::vector<TreeEntry>, std::error_code>
BuildDirectoryTree::ls_sync(const Path& path,
                            const OpenContext& context) const {
  return m_impl->ls_sync(path, context);
}

void BuildDirectoryTree::start() const {
  m_impl->start();
}

bool BuildDirectoryTree::is_requested(const Path& path) const {
  return m_impl->is_requested(path);
}

std::string BuildDirectoryTree::status_report() const {
  return m_impl->status_report();
}

OpenSender BuildDirectoryTree::open(Path path,
                                    const OpenContext& context) const {
  // Give the task a start scheduler before type erasure; inline leaves
  // continuations on whichever thread completes them.
  return stdexec::write_env(
      m_impl->open(std::move(path), context),
      stdexec::prop{stdexec::get_start_scheduler, stdexec::inline_scheduler{}});
}

Subscription BuildDirectoryTree::subscribe_to_changes(
    const std::function<void(const DirectoryTreeDiff&)>& callback) const {
  return m_impl->subscribe_to_changes(callback);
}

}  // namespace makebelieve
