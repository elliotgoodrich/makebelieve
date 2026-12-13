// SPDX-License-Identifier: MIT
#include "builddirectorytree.hpp"

#include "buildcache.hpp"
#include "buildcoordinator.hpp"
#include "buildpermits.hpp"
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

// Creates every missing directory on the way to @a output's parent inside
// @a tree, so write_file()'s precondition that the parent exists holds even
// for a nested output like `@/out/foo.o`.
void ensure_parent_directories(InMemoryDirectoryTree& tree,
                               const std::filesystem::path& output) {
  std::filesystem::path directory;
  for (const std::filesystem::path& part : output.parent_path()) {
    directory /= part;
    if (!tree.status_sync(directory).has_value()) {
      tree.make_directory(directory);
    }
  }
}

// Removes @a output from @a tree along with any directories that removing it
// leaves empty, undoing ensure_parent_directories().
void remove_with_empty_parents(InMemoryDirectoryTree& tree,
                               const std::filesystem::path& output) {
  if (!tree.status_sync(output).has_value()) {
    return;
  }
  tree.remove(output);
  for (std::filesystem::path directory = output.parent_path();
       !directory.empty(); directory = directory.parent_path()) {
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

// The trees whose gate - which source changes, and reloads of the manifest,
// are made under - this thread holds: a reload asked for while one is held is
// left to whoever holds it, rather than waiting on it.
thread_local std::vector<const void*> t_gates_held;

// Notes, for as long as it lives, that this thread holds @a tree's gate.
class GateHeld {
 public:
  explicit GateHeld(const void* tree) { t_gates_held.push_back(tree); }
  ~GateHeld() { t_gates_held.pop_back(); }
  GateHeld(const GateHeld&) = delete;
  GateHeld& operator=(const GateHeld&) = delete;
  GateHeld(GateHeld&&) = delete;
  GateHeld& operator=(GateHeld&&) = delete;

  // Whether this thread holds @a tree's gate.
  [[nodiscard]] static bool holds(const void* tree) {
    return std::ranges::contains(t_gates_held, tree);
  }
};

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

// @a output as an input of the builds that read it, kept apart from source
// files by its `@/`.
std::filesystem::path as_input(const std::filesystem::path& output) {
  return output.empty() ? std::filesystem::path("@")
                        : std::filesystem::path("@") / output;
}

// Whether @a error says there is nothing at a path: neither it nor, perhaps,
// a directory on the way to it.
bool is_missing(const std::error_code& error) {
  return error == std::errc::no_such_file_or_directory ||
         error == std::errc::not_a_directory;
}

// The name of @a action as a manifest spells it.
std::string_view to_string(Manifest::Action action) {
  switch (action) {
    case Manifest::Action::Run:
      return "run";
    case Manifest::Action::Capture:
      return "capture";
    case Manifest::Action::Copy:
      return "copy";
    case Manifest::Action::Tracing:
      return "tracing";
    case Manifest::Action::Status:
      return "status";
  }
  return "unknown";
}

// The content of a `tracing` output: the trace so far, or an empty one when
// nothing is being traced.
std::string trace_snapshot() {
  return g_tracer != nullptr ? g_tracer->snapshot() : std::string("[]\n");
}

// Appends @a output as a manifest names it, `@/` and all.
void append_output(std::string& report, const std::filesystem::path& output) {
  report += k_generated_prefix;
  report += FileSystemUtil::path_to_utf8(output);
}

// Appends @a command as its manifest line spells it after the `=`.
void append_command(std::string& report, const Command& command) {
  report += to_string(command.action);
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
  std::filesystem::path file;
  std::size_t line = 0;
  std::string rule;

  // The source file - or `@/` and the output - a pattern matched to claim
  // the path. Empty for a simple rule.
  std::filesystem::path matched;

  [[nodiscard]] friend bool operator==(const Claim&, const Claim&) = default;
};

// What a manifest's rules declare, given the files their patterns match.
struct Expansion {
  // Each path exactly one rule claims, mapped to the command that builds it.
  std::map<std::filesystem::path, Command> commands;

  // Each path more than one rule claims, mapped to every claim on it in line
  // order. Nothing builds it, and opening it fails.
  std::map<std::filesystem::path, std::vector<Claim>> conflicts;
};

// Calls @a visit with the path of each file beneath @a directory of
// @a source - only those directly in it unless @a recursive - relative to
// @a source's root. A directory that is missing or cannot be listed holds
// nothing.
void for_each_file(const DirectoryTree& source,
                   const std::filesystem::path& directory,
                   bool recursive,
                   std::invocable<const std::filesystem::path&> auto&& visit) {
  std::vector<std::filesystem::path> pending = {directory};
  while (!pending.empty()) {
    const std::filesystem::path listed = std::move(pending.back());
    pending.pop_back();
    const auto entries = DirectoryTreeUtil::ls(source, listed);
    if (!entries.has_value()) {
      continue;
    }
    for (const TreeEntry& entry : *entries) {
      std::filesystem::path path =
          listed.empty() ? entry.name : listed / entry.name;
      if (std::holds_alternative<FileInfo>(entry.info)) {
        visit(path);
      } else if (recursive) {
        pending.push_back(std::move(path));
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
  void add(const std::filesystem::path& directory, bool recursive) {
    std::filesystem::path key = FileSystemUtil::path_key(directory);
    bool& lists_beneath = m_directories[key];
    lists_beneath = lists_beneath || recursive;
    // Each directory held has its ancestors held already.
    while (!key.empty()) {
      key = key.parent_path();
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
    const auto key = [](const std::filesystem::path& path) {
      return FileSystemUtil::path_key(path.lexically_normal());
    };
    const auto beneath_recursive = [&](const std::filesystem::path& at) {
      return std::ranges::any_of(
          m_directories.ancestors(at),
          [](const auto& entry) { return entry.second; });
    };
    return std::ranges::any_of(diff.changed_listings,
                               [&](const std::filesystem::path& path) {
                                 const std::filesystem::path k = key(path);
                                 return m_directories.contains(k) ||
                                        beneath_recursive(k);
                               }) ||
           std::ranges::any_of(diff.changed_subtrees,
                               [&](const std::filesystem::path& path) {
                                 const std::filesystem::path k = key(path);
                                 return !m_directories.subtree(k).empty() ||
                                        beneath_recursive(k);
                               });
  }
};

// What reading a manifest and every file it imports found: their rules, or
// why - one problem per line - they could not be read or have lines that
// cannot be accepted; and, either way, what a change to would change them.
struct LoadedManifest {
  std::expected<std::vector<Manifest::Rule>, std::string> rules;

  // Every manifest file read, or looked for and missing.
  std::vector<std::filesystem::path> files;

  // The directories whose entries decide which files a pattern import
  // matches.
  PatternDirectories directories;

  // Each import of an output - a generated manifest - with the directory of
  // outputs it gives that manifest, whose lookups wait for it.
  struct Generated {
    std::filesystem::path prefix;
    std::filesystem::path output;
  };
  std::vector<Generated> generated;

  // The text of each generated manifest whose rules were taken: the one just
  // built, or the last good one.
  std::map<std::filesystem::path, std::string> generated_texts;

  // Why a generated manifest's latest text was passed over for its last good
  // one, or for nothing, one problem per line - which, unlike a problem
  // anywhere else, rejects only that manifest.
  std::string generated_problems;
};

// The text of the generated manifest @a output as built, if it is up to date
// and built without failing.
using GeneratedReader =
    std::function<std::optional<std::string>(const std::filesystem::path&)>;

// Reads the manifest in @a source and, as its imports say, the files it
// imports, and theirs - a generated manifest's text as @a read_generated
// gives it, or else as @a last_good last had it. No manifest at all means no
// rules.
LoadedManifest load_manifest(
    const DirectoryTree& source,
    const GeneratedReader& read_generated = {},
    const std::map<std::filesystem::path, std::string>& last_good = {}) {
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
  // NOLINTNEXTLINE(misc-no-recursion): as deep as imports go, which end
  const auto load = [&](const auto& self, const std::filesystem::path& file,
                        const Manifest::Context& context,
                        std::vector<std::filesystem::path>& chain,
                        const std::string* given)
      -> std::optional<std::set<std::string, std::less<>>> {
    const std::string name = FileSystemUtil::path_to_utf8(file);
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
      problem(std::format("{}: {}", name, text.error().message()));
      return std::nullopt;
    }

    const Manifest parsed = Manifest::parse(*text, context);
    for (const Manifest::Error& error : parsed.errors()) {
      problem(std::format("{}:{}: {}", name, error.line, error.message));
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
            [&](const std::filesystem::path& path) {
              if (std::optional<Manifest::Import> matched =
                      Manifest::instantiate(
                          import, FileSystemUtil::path_to_utf8(path))) {
                imports.push_back(std::move(*matched));
              }
            });
      }
      for (const Manifest::Import& one : imports) {
        if (std::ranges::any_of(chain, [&](const std::filesystem::path& in) {
              return FileSystemUtil::path_key(in) ==
                     FileSystemUtil::path_key(one.path);
            })) {
          problem(
              std::format("{}:{}: `{}` imports `{}`, which imports it in "
                          "turn, so its outputs would never end",
                          name, one.line, one.text,
                          FileSystemUtil::path_to_utf8(one.path)));
          continue;
        }
        Manifest::Context imported{
            .prefix = one.prefix,
            .directory = one.directory.value_or(one.path.parent_path()),
            .variables = {},
            .rules = one.rules};
        for (const auto& [variable, set] : one.variables) {
          imported.variables.emplace(variable, set.value);
        }
        chain.push_back(one.path);
        std::optional<std::set<std::string, std::less<>>> used;
        const std::string imported_name =
            FileSystemUtil::path_to_utf8(one.path);
        if (!imported_name.starts_with("@/")) {
          used = self(self, one.path, imported, chain, nullptr);
        } else {
          // Its text as just built, else as last loaded - each taken only if
          // it, and everything it imports, loads without a problem, which
          // is otherwise reported as one of its own.
          const std::filesystem::path output =
              FileSystemUtil::path_from_utf8(imported_name.substr(2));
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
            for (std::string& text : std::ranges::subrange(
                     problems.begin() +
                         static_cast<std::ptrdiff_t>(problems_before),
                     problems.end())) {
              if (!std::ranges::contains(generated_problems, text)) {
                generated_problems.push_back(std::move(text));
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
                                name, set.line, one.text, variable,
                                FileSystemUtil::path_to_utf8(one.path)));
          }
        }
      }
    }
    return parsed.used_variables();
  };

  std::vector<std::filesystem::path> chain = {
      std::filesystem::path(k_manifest_name)};
  load(load, chain.front(), Manifest::Context{}, chain, nullptr);
  for (const std::string& text : generated_problems) {
    if (!loaded.generated_problems.empty()) {
      loaded.generated_problems += '\n';
    }
    loaded.generated_problems += text;
  }

  for (const Manifest::Error& error : Manifest::link(rules)) {
    problem(std::format("{}:{}: {}", FileSystemUtil::path_to_utf8(error.file),
                        error.line, error.message));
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
  std::map<std::filesystem::path, std::vector<Claim>> claims;
  const auto claim = [&](const Manifest::Rule& rule,
                         const Manifest::Rule& simple,
                         std::filesystem::path matched) {
    claims[simple.output].push_back(
        Claim{.command = Command{.output = simple.output,
                                 .action = simple.action,
                                 .text = simple.command,
                                 .directory = simple.directory,
                                 .directory_output = simple.directory_output},
              .file = rule.file,
              .line = rule.line,
              .rule = rule.text,
              .matched = std::move(matched)});
  };
  for (const Manifest::Rule& rule : rules) {
    if (!rule.is_pattern()) {
      claim(rule, rule, {});
      continue;
    }
    if (rule.pattern->over_outputs) {
      continue;  // below, once there are outputs to match
    }
    for_each_file(source, rule.pattern->directory, rule.pattern->recursive,
                  [&](const std::filesystem::path& path) {
                    if (const std::optional<Manifest::Rule> matched =
                            Manifest::instantiate(
                                rule, FileSystemUtil::path_to_utf8(path))) {
                      claim(rule, *matched, path);
                    }
                  });
  }

  // A pattern over outputs matches every path claimed so far, which may be
  // what lets another match, so go round until nothing is added - matching
  // each path once per rule. The manifest rejects patterns that could feed
  // themselves, so this ends.
  std::set<std::pair<std::size_t, std::filesystem::path>> tried;
  for (bool added = true; added;) {
    added = false;
    for (std::size_t index = 0; index < rules.size(); ++index) {
      const Manifest::Rule& rule = rules[index];
      if (!rule.is_pattern() || !rule.pattern->over_outputs) {
        continue;
      }
      std::vector<std::pair<Manifest::Rule, std::filesystem::path>> matches;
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
        if (std::optional<Manifest::Rule> matched = Manifest::instantiate(
                rule, FileSystemUtil::path_to_utf8(output))) {
          matches.emplace_back(std::move(*matched), output);
        }
      }
      for (const auto& [matched, output] : matches) {
        claim(rule, matched, std::filesystem::path("@") / output);
        added = true;
      }
    }
  }

  // A path claimed with something claimed inside it is a directory, and each
  // claim on it, which would make it a file, conflicts with every claim
  // inside it.
  std::set<std::filesystem::path> directories;
  for (const auto& [output, others] : claims) {
    for (std::filesystem::path parent = output.parent_path(); !parent.empty();
         parent = parent.parent_path()) {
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
    for (std::filesystem::path parent = output.parent_path(); !parent.empty();
         parent = parent.parent_path()) {
      if (directories.contains(parent)) {
        const std::vector<Claim>& above = claims.at(parent);
        all.insert(all.end(), above.begin(), above.end());
      }
    }
    if (all.size() == 1) {
      expansion.commands.emplace(output, std::move(all.front().command));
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
  // results) with the change to m_commands behind it, so a build that finishes
  // just as its rule is removed cannot write the output back. Taken before
  // m_mutex, and held while m_structure notifies subscribers, so a subscriber
  // must not open() through us from its callback.
  std::mutex m_layout_mutex;

  // Guards all the build bookkeeping below, which reads (on filesystem threads)
  // and source-change notifications (on the source's watcher thread) race over.
  // Never held across a call to the runner or m_structure, so a synchronous
  // runner or a subscriber reading back through us cannot deadlock on it.
  std::mutex m_mutex;

  // Names used by the dependency index and by builds recording their reads.
  PathPool m_dependency_paths;

  // The rules of the manifest as last accepted, and every directory whose list
  // of children decides which files their patterns match. Touched only by the
  // constructor and the source-change callback, so unguarded.
  std::vector<Manifest::Rule> m_rules;
  PatternDirectories m_pattern_directories;

  // Every manifest file the manifest was last read from, or looked for, and
  // the directories deciding which files its pattern imports match, as
  // load_manifest() found them: a change to any is a change to the manifest.
  // Touched only as m_rules is.
  std::vector<std::filesystem::path> m_manifest_files;
  PatternDirectories m_import_directories;

  // Every declared output mapped to the command that (re)builds it, following
  // the manifest and the files its patterns match as they change.
  std::map<std::filesystem::path, Command> m_commands;

  // Every path more than one rule claims right now, as expand_rules() found
  // it: not in m_commands, never built, shown with its placeholder, and
  // failing whatever opens it.
  std::map<std::filesystem::path, std::vector<Claim>> m_conflicts;

  // Outputs that need (re)building: every output but a `status` output, which
  // nobody builds, starts stale; a successful build clears it, an input change
  // marks it stale again.
  std::set<std::filesystem::path> m_stale;

  struct ActiveBuild {
    // The command as it was when claimed, even if its rule changes mid-build.
    Command command;

    // Set when the coordinator starts the command.
    bool running = false;

    // Outputs opened, looked up or listed through us, mapped to whether they
    // were listed. Tracing sees only the source.
    std::unordered_map<Path, bool> reads;
  };

  // Builds from claim to completion, in path order for status reports. An
  // output both active and stale changed after its build was claimed.
  std::map<std::filesystem::path, ActiveBuild> m_active_builds;

  // Each output's build attempts, as the coordinator knows them: the one
  // under way or last run, and the next, created by an open that arrived
  // after the output changed mid-build and started once that build ends.
  struct Attempts {
    BuildCoordinator::AttemptPtr current;
    BuildCoordinator::AttemptPtr next;

    // The output's count of m_invalidations when `current` started, so its
    // result is kept in the cache only if nothing invalidated it since.
    std::uint64_t invalidations_at_start = 0;

    // Whether `current` was stopped because its output changed while
    // something waited on it, or on `next`: whatever it gives is thrown away
    // and the next build started, which those waiting go on to wait for.
    bool abandoned = false;

    // How many builds in a row have been abandoned, up to
    // k_max_abandoned_in_a_row.
    unsigned abandoned_in_a_row = 0;

    // How many waits are on `current` or `next`, as bring_up_to_date() counts
    // them.
    unsigned waiters = 0;
  };
  std::map<std::filesystem::path, Attempts> m_attempts;

  // The builds under way, or finished since, that looked up each output
  // through the mount while it was unbuilt, out of date or building: they saw
  // what it was before, and so go out of date once it is built. A build that
  // goes on to open the output waits for it to be up to date, and so is
  // dropped.
  std::map<std::filesystem::path, std::set<std::filesystem::path>>
      m_saw_out_of_date;

  // Outputs opened at least once - or, with BuildMode::all, every output but a
  // report, as soon as it is declared - which an input change rebuilds unasked
  // unless m_mode is BuildMode::requested or BuildMode::once; see
  // rebuilds_unasked().
  std::set<std::filesystem::path> m_materialized;

  // Which outputs are built unasked, though BuildMode::all acts as
  // BuildMode::predicted until m_started; see builds_everything().
  const BuildMode m_mode;

  // Whether start() has been called.
  bool m_started = false;

  // With BuildMode::predicted, how long a build nobody waited on may go
  // unread before its output stops being rebuilt unasked.
  const std::chrono::steady_clock::duration m_unread_timeout;

  // When each output was first built, since it was last opened, by a build
  // nobody waited on - with BuildMode::predicted, the start of the time it
  // has to be read in to go on being rebuilt unasked. Opening it erases it.
  std::map<std::filesystem::path, std::chrono::steady_clock::time_point>
      m_unread_since;

  // The id of the last build started, which ties the arrow drawn from the open
  // that asked for it to the build itself.
  std::uint64_t m_last_build_id = 0;

  // The rows builds are recorded on, one per build running at once.
  TraceLanePool m_build_lanes{"build"};

  // Guards m_busy_lanes, which is its own concern and never held with another
  // lock.
  std::mutex m_lane_mutex;

  // The row each build under way is being recorded on, so its end lands on the
  // same row its beginning did.
  std::unordered_map<std::filesystem::path, TraceLane> m_busy_lanes;

  // The inputs each built output last read. Kept so a rebuild can refresh
  // m_dependents when an output's set of inputs changes.
  std::unordered_map<Path, std::vector<Path>> m_dependencies;

  // The reverse of m_dependencies: each input's FileSystemUtil::path_key
  // mapped to the outputs that read it, and whether each listed it, matched
  // against a change to find what to rebuild. Ordered, so that everything
  // beneath a path is a run starting at it.
  using Readers = std::map<Path, bool>;
  std::map<Path, Readers> m_dependents;

  // How many times each output has gone stale through invalidate(), or had
  // its rule removed: a build started at one count describes the output only
  // while the count stands.
  std::map<std::filesystem::path, std::uint64_t> m_invalidations;

  // The hash of each output's content as served, kept while there is a cache,
  // so a build that reads the output can record what it read.
  std::map<std::filesystem::path, std::string> m_hashes;

  // Where builds are kept across runs; may be null.
  BuildCache* m_cache;

  // Taken around each change to m_cache, before m_mutex, so a build's record
  // is stored only if nothing invalidated the build first, and an
  // invalidation's dropping of records always comes after any such store.
  std::mutex m_cache_mutex;

  CommandRunner m_runner;

  // Used when the tree is given no coordinator: no limit on builds, and no
  // request found to come from any.
  std::optional<exec::static_thread_pool> m_own_workers;
  std::optional<BuildCoordinator> m_own_coordinator;

  // Runs every build and holds every open that waits on one.
  BuildCoordinator* m_coordinator;

  // Told why a changed manifest was rejected; may be empty.
  ManifestErrorHandler m_on_manifest_error;

  // Told of each build that failed; may be empty.
  BuildFailureHandler m_on_build_failure;

  // Why an output's last build failed: what it ran, how that went wrong, and
  // an output it read that had failed, if one did - which for a copy of that
  // output is the reason enough, but for a command may not be, as it may have
  // dealt with that and failed for another reason.
  struct Failure {
    Command command;
    std::error_code error;
    std::string standard_error;
    std::optional<std::filesystem::path> failed_input;
    bool copies_failed_input = false;
  };

  // Every output whose last build failed, until one succeeds or its rule goes.
  std::map<std::filesystem::path, Failure> m_failures;

  // With BuildMode::once, the outputs in m_failures whose inputs and rule
  // have not changed since that build started, which an open fails as
  // rather than building again. Cleared by invalidate(), which every such
  // change goes through, and with m_failures.
  std::set<std::filesystem::path> m_standing_failures;

  // Every declared `status` output, kept in step with m_commands.
  std::vector<std::filesystem::path> m_status_outputs;

  // How many times what a `status` output shows may have changed, and the
  // count that the `status` outputs show: behind it, they are out of date.
  std::uint64_t m_status_version = 0;
  std::uint64_t m_status_written = 0;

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

  // Each directory looks beneath which wait for an output, as hold_lookups()
  // made them. Guarded by m_holds_mutex, which is its own concern and never
  // held with another lock.
  struct Hold {
    std::filesystem::path directory;
    std::filesystem::path output;

    // Whether a look at the directory itself waits too, as it may not be
    // there until the output is.
    bool itself = false;
  };
  std::mutex m_holds_mutex;
  std::list<Hold> m_holds;

  // The text of each generated manifest whose rules are in use, which a later
  // load falls back on if what it is built as next cannot be. Touched only
  // with the gate held.
  std::map<std::filesystem::path, std::string> m_generated_texts;

  // The hold each import of a generated manifest puts on lookups in its
  // directory of outputs, by that directory and the manifest. Touched only
  // with the gate held.
  std::map<std::pair<std::filesystem::path, std::filesystem::path>,
           Subscription>
      m_generated_holds;

  // Every output imported as a manifest. Guarded by m_mutex.
  std::set<std::filesystem::path> m_generated_outputs;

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
    std::map<std::filesystem::path, SnapshotFile> files;
    std::set<std::filesystem::path> directories;
    std::chrono::file_clock::time_point taken;
  };

  // What each directory output serves, once built. Guarded by m_mutex.
  std::map<std::filesystem::path, Snapshot> m_snapshots;

  // What each directory output held when it was last built in an earlier
  // run, whose record no longer held, so nothing is served from it yet: what
  // its next build compares against in place of what is served, and drops
  // once that is published. Guarded by m_mutex.
  std::map<std::filesystem::path, Snapshot> m_baselines;

  // The hold each directory output puts on looks inside it, so nothing is
  // seen there until it is built. Touched only with the gate held.
  std::map<std::filesystem::path, Subscription> m_directory_holds;

  // Whether the manifest is to be reloaded once whoever holds the gate is
  // done: a generated manifest was built while it was held.
  std::atomic<bool> m_reload_pending = false;

  // Every build under way. Destruction requests a stop through it, telling
  // those builds their results are no longer wanted, then joins it, so none
  // completes into a tree that is gone.
  stdexec::counting_scope m_builds;

  // Drains the source-change callback on teardown: the callback holds the gate
  // while it touches our state and bails if closed, and the destructor closes
  // it (waiting out any callback in progress) before destroying that state. A
  // shared_ptr so the callback can lock it safely even after we are gone.
  struct Gate {
    std::mutex mutex;
    bool open = true;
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
    const GateHeld held(this);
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
            const GateHeld held(this);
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
        std::set<std::filesystem::path> imported;
        restore_from_cache(false);
        while (restored_generated(imported)) {
          reload_manifest();
          restore_from_cache(false);
        }
        restore_from_cache(true);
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
      const std::filesystem::path& path,
      const OpenContext& context) {
    record_look(path, context, false);
    return m_structure.status_sync(path);
  }

  [[nodiscard]] std::expected<std::vector<TreeEntry>, std::error_code> ls_sync(
      const std::filesystem::path& path,
      const OpenContext& context) {
    record_look(path, context, true);
    return m_structure.ls_sync(path);
  }

  // status_sync() once the holds @a path lies beneath let a look through, as
  // BuildDirectoryTreeTestUtil::hold_lookups() describes - at once for nobody's
  // look.
  [[nodiscard]] StatusSender status(const std::filesystem::path& path,
                                    const OpenContext& context) {
    std::vector<std::filesystem::path> outputs;
    if (context.requester_pid != 0) {
      outputs = held_outputs(path, false);
    }
    if (outputs.empty()) {
      return stdexec::just() | stdexec::then([this, path, context] {
               return status_sync(path, context);
             });
    }
    // Inline, as for open(): its continuations run wherever the coordinator
    // completes them.
    return stdexec::write_env(status_after(std::move(outputs), path, context),
                              stdexec::prop{stdexec::get_start_scheduler,
                                            stdexec::inline_scheduler{}});
  }

  // As status(), for ls_sync().
  [[nodiscard]] ListSender ls(const std::filesystem::path& path,
                              const OpenContext& context) {
    std::vector<std::filesystem::path> outputs;
    if (context.requester_pid != 0) {
      outputs = held_outputs(path, true);
    }
    if (outputs.empty()) {
      return stdexec::just() | stdexec::then([this, path, context] {
               return ls_sync(path, context);
             });
    }
    return stdexec::write_env(ls_after(std::move(outputs), path, context),
                              stdexec::prop{stdexec::get_start_scheduler,
                                            stdexec::inline_scheduler{}});
  }

  exec::task<std::expected<EntryInfo, std::error_code>> status_after(
      std::vector<std::filesystem::path> outputs,
      std::filesystem::path path,
      OpenContext context) {
    if (const std::expected<void, std::error_code> held =
            co_await wait_for_holds(std::move(outputs), context);
        !held.has_value()) {
      co_return std::unexpected(held.error());
    }
    co_return status_sync(path, context);
  }

  exec::task<std::expected<std::vector<TreeEntry>, std::error_code>> ls_after(
      std::vector<std::filesystem::path> outputs,
      std::filesystem::path path,
      OpenContext context) {
    if (const std::expected<void, std::error_code> held =
            co_await wait_for_holds(std::move(outputs), context);
        !held.has_value()) {
      co_return std::unexpected(held.error());
    }
    co_return ls_sync(path, context);
  }

  // Records, against the build whose command @a context says asked, that it
  // looked up - or, if @a listed, listed - @a path through the mount. A
  // request from anything else, such as a command outside any build,
  // records nothing.
  void record_look(const std::filesystem::path& path,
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
    const std::optional<std::filesystem::path> reader =
        m_coordinator->resolve(context.requester_pid);
    if (!reader.has_value()) {
      return;
    }
    const std::filesystem::path output = path.lexically_normal();
    if (output.has_root_path()) {
      return;
    }
    const std::lock_guard lock(m_mutex);
    const auto active = m_active_builds.find(*reader);
    if (active == m_active_builds.end()) {
      return;
    }
    bool& was_listed =
        active->second.reads[m_dependency_paths.intern(as_input(output))];
    was_listed = was_listed || listed;
    // What it saw of an output that is not yet what it will be.
    if (output != *reader && m_commands.contains(output) &&
        (m_stale.contains(output) || m_active_builds.contains(output))) {
      m_saw_out_of_date[output].insert(*reader);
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
      const auto rule = m_commands.find(output);
      if (Manifest::is_report(build.command.action) ||
          rule == m_commands.end() ||
          Manifest::is_report(rule->second.action)) {
        continue;
      }
      append_output(report, output);
      report += build.running ? " building: " : " waiting to build: ";
      append_command(report, build.command);
      if (m_failures.contains(output)) {
        report += " (its last build failed)";
      }
      report += '\n';
    }
    for (const auto& [output, failure] : m_failures) {
      if (!m_active_builds.contains(output)) {
        append_failure(report, output, failure,
                       failure.failed_input.has_value() &&
                           is_failing(*failure.failed_input));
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
  [[nodiscard]] exec::task<std::error_code> build_now(
      std::filesystem::path path,
      OpenContext context) {
    const std::filesystem::path output = path.lexically_normal();
    std::optional<std::filesystem::path> requester;
    if (context.requester_pid != 0 &&
        (is_declared(output) || read_inside_directory_output(output))) {
      // Unlocked: it may read /proc.
      requester = m_coordinator->resolve(context.requester_pid);
    }
    co_return co_await build_as(output, std::move(requester),
                                context.trace_lane);
  }

  // As build_now, for a request already found to come from the build of
  // @a requester, or from none.
  [[nodiscard]] exec::task<std::error_code> build_as(
      std::filesystem::path output,
      std::optional<std::filesystem::path> requester,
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
    co_return co_await wait_up_to_date(output, std::move(requester), lane);
  }

  // Counts one wait fewer on a build of @a output, as bring_up_to_date()
  // says.
  void stop_waiting(const std::filesystem::path& output) {
    const std::lock_guard lock(m_mutex);
    // Its rule may have left the manifest, and come back, meanwhile.
    if (const auto attempts = m_attempts.find(output);
        attempts != m_attempts.end() && attempts->second.waiters > 0) {
      --attempts->second.waiters;
    }
  }

  // Waits, as a request from the build of @a requester or from none, for the
  // build that brings the declared @a output up to date, if it needs one, and
  // returns its error. One abandoned as its output changed is waited through,
  // on to the build that replaced it.
  // NOLINTNEXTLINE(misc-no-recursion): see launch_build.
  [[nodiscard]] exec::task<std::error_code> wait_up_to_date(
      std::filesystem::path output,
      std::optional<std::filesystem::path> requester,
      std::optional<TraceLane> lane) {
    // Counted once for every build waited on in turn, so it is never seen
    // waiting on nothing between them; and uncounted however this ends -
    // stopped, even.
    bool counted = false;
    const ScopeGuard waited([this, &output, &counted] {
      if (counted) {
        stop_waiting(output);
      }
    });
    while (true) {
      const std::expected<BuildCoordinator::AttemptPtr, std::error_code>
          target = bring_up_to_date(output, lane, counted);
      if (!target.has_value()) {
        co_return target.error();
      }
      if (*target == nullptr) {
        co_return std::error_code{};
      }
      const std::error_code error =
          co_await m_coordinator->wait_as(*target, requester);
      if (error != superseded()) {
        co_return error;
      }
    }
  }

  // Makes looks beneath @a directory wait for @a output, as
  // BuildDirectoryTreeTestUtil::hold_lookups() describes - and, if
  // @a itself, a look at @a directory too.
  [[nodiscard]] Subscription hold_lookups(
      const std::filesystem::path& directory,
      const std::filesystem::path& output,
      bool itself = false) {
    std::list<Hold>::iterator ours;
    {
      const std::lock_guard lock(m_holds_mutex);
      ours = m_holds.insert(m_holds.end(),
                            Hold{.directory = directory_key(directory),
                                 .output = directory_key(output),
                                 .itself = itself});
    }
    return Subscription([this, ours] {
      const std::lock_guard lock(m_holds_mutex);
      m_holds.erase(ours);
    });
  }

  exec::task<std::expected<std::shared_ptr<const OpenedFile>, std::error_code>>
  open(std::filesystem::path path, OpenContext context) {
    if (const auto stop = co_await stdexec::get_stop_token();
        stop.stop_requested()) {
      co_return std::unexpected(
          std::make_error_code(std::errc::operation_canceled));
    }
    // Beneath a hold, the file may not be there - or not be what it will be -
    // until its output is.
    if (std::vector<std::filesystem::path> outputs = held_outputs(path, false);
        !outputs.empty()) {
      if (const std::expected<void, std::error_code> held =
              co_await wait_for_holds(std::move(outputs), context);
          !held.has_value()) {
        co_return std::unexpected(held.error());
      }
    }
    if (const auto error = co_await build_now(path, context)) {
      co_return std::unexpected(error);
    }
    // Its build may have succeeded just as the path became a conflict, which
    // left only the placeholder in place.
    if (is_conflicting(path.lexically_normal())) {
      co_return std::unexpected(std::make_error_code(std::errc::io_error));
    }
    co_return co_await m_structure.open(path);
  }

  void start() {
    std::vector<std::filesystem::path> outputs;
    {
      const std::lock_guard lock(m_mutex);
      if (std::exchange(m_started, true) || m_mode != BuildMode::all) {
        return;
      }
      for (const auto& [output, command] : m_commands) {
        if (!Manifest::is_report(command.action)) {
          m_materialized.insert(output);
          outputs.push_back(output);
        }
      }
    }
    // Unlocked: a build that completes inline calls finish_build from inside.
    // Nothing traced asked for these, so no arrow leads to them.
    for (const std::filesystem::path& output : outputs) {
      start_build(output, std::nullopt);
    }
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
            std::erase_if(filtered.changed_paths,
                          [&](const std::filesystem::path& path) {
                            const auto it = m_commands.find(path);
                            return it != m_commands.end() &&
                                   Manifest::is_report(it->second.action);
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
  void tell_of(std::vector<std::filesystem::path> outputs) {
    if (outputs.empty()) {
      return;
    }
    std::vector<std::function<void(const DirectoryTreeDiff&)>> callbacks;
    {
      const std::lock_guard lock(m_subscribers_mutex);
      callbacks.assign(m_subscribers.begin(), m_subscribers.end());
    }
    DirectoryTreeDiff diff;
    for (std::filesystem::path& output : outputs) {
      diff.changed_paths.insert(std::move(output));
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
  [[nodiscard]] Outcome ingest(const std::filesystem::path& output,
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
  // not, which keeps the copy, and mtime, it had - in what is served, or else
  // in its baseline from an earlier run. A symbolic link is taken for the
  // file it names, but not followed into a directory. Fails if @a root cannot
  // be walked, or a file in it copied.
  [[nodiscard]] std::expected<Snapshot, std::error_code> take_snapshot(
      // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): as named above
      const std::filesystem::path& output,
      const std::filesystem::path& root) {
    Snapshot previous;
    {
      const std::lock_guard lock(m_mutex);
      if (const auto it = m_snapshots.find(output); it != m_snapshots.end()) {
        previous = it->second;
      } else if (const auto baseline = m_baselines.find(output);
                 baseline != m_baselines.end()) {
        previous = baseline->second;
      }
    }
    const auto now = std::chrono::file_clock::now();
    Snapshot snapshot{.files = {}, .directories = {}, .taken = now};
    std::error_code error;
    for (std::filesystem::recursive_directory_iterator it(root, error), end;
         !error && it != end; it.increment(error)) {
      const std::filesystem::directory_entry& entry = *it;
      std::filesystem::path path = entry.path().lexically_relative(root);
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
        snapshot.directories.insert(std::move(path));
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
            snapshot.files.emplace(std::move(path), kept->second).first->second;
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
          std::move(path),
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
    std::uint64_t invalidations_at_start = 0;
  };

  // A build claimed under m_mutex, for launch_build to start once it is
  // released.
  struct Launch {
    std::filesystem::path output;
    BuildCoordinator::AttemptPtr attempt;
    Command command;
    std::uint64_t build_id = 0;

    // The trace row whose span asked for the build, which its arrow is drawn
    // from. Without one there is no arrow, since there is no span to bind it
    // to.
    std::optional<TraceLane> origin;
  };

  // The build that brings @a output up to date, as build_now describes, or
  // nullptr if it is up to date already or not declared - or, with
  // BuildMode::once, the error of its last build if that failure stands,
  // decided under the same lock as claiming a build, so a failure that comes
  // to stand meanwhile is never built again. A build started here is traced
  // as asked for by @a origin's span. Unless @a counted, the caller is
  // counted as waiting on the build returned, and @a counted set, until it
  // calls stop_waiting().
  // NOLINTNEXTLINE(misc-no-recursion): see launch_build.
  std::expected<BuildCoordinator::AttemptPtr, std::error_code> bring_up_to_date(
      const std::filesystem::path& output,
      std::optional<TraceLane> origin,
      bool& counted) {
    BuildCoordinator::AttemptPtr target;
    std::optional<Launch> launch;
    bool status_output = false;
    {
      const std::lock_guard lock(m_mutex);
      const auto command = m_commands.find(output);
      if (command == m_commands.end()) {
        return nullptr;
      }
      status_output = command->second.action == Manifest::Action::Status;
    }
    // Built by nobody, so never stale - unless its rule changed since, which
    // read_status() finds, and the output is brought up to date as any other.
    if (status_output && read_status(output)) {
      return nullptr;
    }
    {
      const std::lock_guard lock(m_mutex);
      const auto command = m_commands.find(output);
      // Changed back to `status`, even: served as it is.
      if (command == m_commands.end() ||
          command->second.action == Manifest::Action::Status) {
        return nullptr;
      }
      m_materialized.insert(output);
      m_unread_since.erase(output);

      // Never in flight: only a change, which ends it, lets it build again.
      if (m_standing_failures.contains(output)) {
        return std::unexpected(m_failures.at(output).error);
      }

      // A trace is out of date the moment anything else happens, so each open
      // takes a fresh one.
      if (command->second.action == Manifest::Action::Tracing &&
          !m_active_builds.contains(output)) {
        m_stale.insert(output);
      }

      Attempts& attempts = m_attempts[output];
      if (m_active_builds.contains(output)) {
        if (!m_stale.contains(output)) {
          target = attempts.current;
        } else {
          if (attempts.next == nullptr) {
            attempts.next =
                m_coordinator->create_attempt(output, attempts.current);
          }
          target = attempts.next;
        }
      } else if (m_stale.contains(output)) {
        launch = claim_build(output);
        launch->origin = origin;
        target = launch->attempt;
      } else {
        return nullptr;
      }
      // Before the build can start, so that a change landing before the
      // caller's wait is registered still finds it waited on.
      if (!std::exchange(counted, true)) {
        ++attempts.waiters;
      }
    }
    // Unlocked: a build that completes inline calls finish_build from inside.
    if (launch.has_value()) {
      launch_build(std::move(*launch));
    }
    return target;
  }

  // The build, as @a self, of a copy of the output @a source, which on success
  // sets @a copied to the version of @a source it copied - shared, not read.
  // NOLINTNEXTLINE(misc-no-recursion): see launch_build.
  exec::task<BuildResult> copy_output(
      std::filesystem::path source,
      BuildCoordinator::AttemptPtr self,
      std::optional<TraceLane> lane,
      std::shared_ptr<std::shared_ptr<const OpenedFile>> copied) {
    // Its input even if the copy fails, so the original building retries it -
    // or, for a conflict, resolving it does.
    if (is_conflicting(source)) {
      co_return std::unexpected(BuildFailure(
          std::make_error_code(std::errc::io_error), {as_input(source)}));
    }
    if (const std::error_code error = co_await wait_up_to_date(
            source, BuildCoordinator::output_of(self), lane)) {
      co_return std::unexpected(BuildFailure(error, {as_input(source)}));
    }
    std::expected<std::shared_ptr<const OpenedFile>, std::error_code> opened =
        co_await m_structure.open(source);
    if (!opened.has_value()) {
      co_return std::unexpected(
          BuildFailure(opened.error(), {as_input(source)}));
    }
    *copied = std::move(*opened);
    co_return BuildOutput{.inputs = {as_input(source)}};
  }

  // @a path as a hold keys it: normalized, without a trailing separator.
  [[nodiscard]] static std::filesystem::path directory_key(
      const std::filesystem::path& path) {
    std::filesystem::path key =
        DirectoryTreeUtil::normalize(path).value_or(path.lexically_normal());
    if (!key.has_filename() && key.has_relative_path()) {
      key = key.parent_path();
    }
    return key;
  }

  // The outputs of the holds that a look at @a path - or, if @a listing, a
  // listing of it - lies beneath, outermost first, leaving out each that is
  // up to date, and so nothing to wait for.
  [[nodiscard]] std::vector<std::filesystem::path> held_outputs(
      const std::filesystem::path& path,
      bool listing) {
    std::vector<std::pair<std::size_t, std::filesystem::path>> held;
    {
      const std::lock_guard lock(m_holds_mutex);
      if (m_holds.empty()) {
        return {};
      }
    }
    const std::optional<std::filesystem::path> normal =
        DirectoryTreeUtil::normalize(path);
    if (!normal.has_value()) {
      return {};
    }
    {
      const std::lock_guard lock(m_holds_mutex);
      for (const Hold& hold : m_holds) {
        if (DirectoryTreeUtil::is_within(*normal, hold.directory) ||
            ((listing || hold.itself) && *normal == hold.directory)) {
          held.emplace_back(
              std::distance(hold.directory.begin(), hold.directory.end()),
              hold.output);
        }
      }
    }
    std::ranges::stable_sort(held, {}, &decltype(held)::value_type::first);
    std::vector<std::filesystem::path> outputs;
    const std::lock_guard lock(m_mutex);
    for (auto& [depth, output] : held) {
      if (awaits_build(output) && !passed_over_locked(output)) {
        outputs.push_back(std::move(output));
      }
    }
    return outputs;
  }

  // Whether an open of @a output would wait, or fail, rather than serve what
  // is there: it is claimed by more than one rule, or built by a command and
  // stale or building.
  // @pre m_mutex is held.
  [[nodiscard]] bool awaits_build(const std::filesystem::path& output) const {
    if (m_conflicts.contains(output)) {
      return true;
    }
    const auto command = m_commands.find(output);
    return command != m_commands.end() &&
           command->second.action != Manifest::Action::Status &&
           (m_stale.contains(output) || m_active_builds.contains(output));
  }

  // Brings each of @a outputs up to date in turn, as an open of it for
  // @a context would, and fails as the first that fails does - except for the
  // output whose own build asks, which would only be waiting on itself.
  exec::task<std::expected<void, std::error_code>> wait_for_holds(
      std::vector<std::filesystem::path> outputs,
      OpenContext context) {
    std::optional<std::filesystem::path> requester;
    if (context.requester_pid != 0) {
      // Unlocked: it may read /proc.
      requester = m_coordinator->resolve(context.requester_pid);
    }
    for (const std::filesystem::path& output : outputs) {
      if (requester == output) {
        continue;
      }
      if (const std::error_code error =
              co_await build_as(output, requester, context.trace_lane)) {
        if (passed_over(output)) {
          continue;
        }
        co_return std::unexpected(error);
      }
    }
    co_return std::expected<void, std::error_code>{};
  }

  // Whether @a output is a generated manifest whose last build failed, and is
  // not being built again: its last good rules stand in for it, so a lookup
  // waits for nothing. @pre m_mutex is held.
  [[nodiscard]] bool passed_over_locked(
      const std::filesystem::path& output) const {
    return m_generated_outputs.contains(output) &&
           m_failures.contains(output) && !m_active_builds.contains(output);
  }

  // Whether every declared output but a report is treated as opened: with
  // BuildMode::all, once started.
  // @pre m_mutex is held.
  [[nodiscard]] bool builds_everything() const {
    return m_mode == BuildMode::all && m_started;
  }

  // Whether a change to @a output's inputs - or a failure of its build -
  // builds it again without anyone opening it. A generated manifest always
  // is, as the rules it declares are needed to look anything up beneath it.
  // Otherwise one materialized is, unless only what is opened is built
  // (BuildMode::requested or BuildMode::once) - or,
  // with BuildMode::predicted, a build of it nobody waited on has gone unread
  // for m_unread_timeout.
  // @pre m_mutex is held.
  [[nodiscard]] bool rebuilds_unasked(
      const std::filesystem::path& output) const {
    if (m_generated_outputs.contains(output)) {
      return true;
    }
    return m_mode != BuildMode::requested && m_mode != BuildMode::once &&
           !unread_too_long(output) && m_materialized.contains(output);
  }

  // Whether, with BuildMode::predicted, a build of @a output nobody waited on
  // has gone unread for m_unread_timeout - so whoever watches it was told it
  // changed when that build was published, and has not read it since.
  // @pre m_mutex is held.
  [[nodiscard]] bool unread_too_long(
      const std::filesystem::path& output) const {
    if (m_mode != BuildMode::predicted) {
      return false;
    }
    const auto since = m_unread_since.find(output);
    return since != m_unread_since.end() &&
           std::chrono::steady_clock::now() - since->second >= m_unread_timeout;
  }

  // As passed_over_locked(), taking m_mutex.
  [[nodiscard]] bool passed_over(const std::filesystem::path& output) {
    const std::lock_guard lock(m_mutex);
    return passed_over_locked(output);
  }

  // Whether @a output is a path the manifest declares, whether one rule
  // claims it or more than one.
  [[nodiscard]] bool is_declared(const std::filesystem::path& output) {
    const std::lock_guard lock(m_mutex);
    return m_commands.contains(output) || m_conflicts.contains(output);
  }

  // Whether @a path lies inside a directory output - so not the output
  // itself - and if so, counts its being opened as an open of that output,
  // whose readers read it still: rebuilt unasked, and not left unread.
  [[nodiscard]] bool read_inside_directory_output(
      const std::filesystem::path& path) {
    const std::lock_guard lock(m_mutex);
    for (std::filesystem::path parent = path.parent_path(); !parent.empty();
         parent = parent.parent_path()) {
      if (const auto command = m_commands.find(parent);
          command != m_commands.end() && command->second.directory_output) {
        m_materialized.insert(parent);
        m_unread_since.erase(parent);
        return true;
      }
    }
    return false;
  }

  // Whether more than one rule claims @a output.
  [[nodiscard]] bool is_conflicting(const std::filesystem::path& output) {
    const std::lock_guard lock(m_mutex);
    return m_conflicts.contains(output);
  }

  // Whether opening @a output fails for now: its last build failed, or more
  // than one rule claims it.
  // @pre m_mutex is held.
  [[nodiscard]] bool is_failing(const std::filesystem::path& output) const {
    return m_failures.contains(output) || m_conflicts.contains(output);
  }

  // Records that the build of @a reader opened @a output, if that build is one
  // of ours under way.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): named by the comment
  void record_read(const std::filesystem::path& reader,
                   const std::filesystem::path& output) {
    const std::lock_guard lock(m_mutex);
    if (const auto active = m_active_builds.find(reader);
        active != m_active_builds.end()) {
      active->second.reads.try_emplace(
          m_dependency_paths.intern(as_input(output)), false);
    }
    // It reads the output once up to date, whatever it saw before.
    if (const auto saw = m_saw_out_of_date.find(output);
        saw != m_saw_out_of_date.end()) {
      saw->second.erase(reader);
    }
  }

  // Marks @a output as building - as the attempt an open is already waiting
  // on, if one is - and returns what launch_build needs to start it.
  // @pre m_mutex is held; @a output is declared, stale and idle.
  Launch claim_build(const std::filesystem::path& output) {
    Attempts& attempts = m_attempts[output];
    BuildCoordinator::AttemptPtr attempt =
        attempts.next != nullptr ? std::exchange(attempts.next, nullptr)
                                 : m_coordinator->create_attempt(output);
    attempts.current = attempt;
    attempts.abandoned = false;
    attempts.invalidations_at_start = m_invalidations[output];
    m_stale.erase(output);
    const Command& command = m_commands.at(output);
    m_active_builds.try_emplace(output, ActiveBuild{.command = command});
    Launch launch{
        .output = output, .attempt = std::move(attempt), .command = command};
    // A `tracing` output is left out of the trace, whose snapshot would
    // otherwise always hold its own unfinished build, and so is a `status`
    // output, which is no build either.
    if (!Manifest::is_report(launch.command.action)) {
      launch.build_id = ++m_last_build_id;
    }
    return launch;
  }

  // Starts @a output's build if it is declared, stale and idle, traced as
  // asked for by @a origin's span.
  // NOLINTNEXTLINE(misc-no-recursion): see launch_build.
  void start_build(const std::filesystem::path& output,
                   std::optional<TraceLane> origin) {
    std::optional<Launch> launch;
    {
      const std::lock_guard lock(m_mutex);
      if (!m_stale.contains(output) || m_active_builds.contains(output) ||
          !m_commands.contains(output)) {
        return;
      }
      launch = claim_build(output);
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
    const std::filesystem::path output = launch.output;
    const std::uint64_t build_id = launch.build_id;
    // As it ran, which the runner takes, for whatever its failure is put down
    // to.
    const Command command = launch.command;

    // Served by the tree itself rather than the runner. A status report is
    // filled in by finish_build, under the lock that orders it with
    // write_status, so it cannot overwrite a newer one.
    if (Manifest::is_report(launch.command.action)) {
      finish_build(
          output, launch.command, launch.attempt, build_id,
          ingest(output,
                 BuildOutput{.content = launch.command.action ==
                                                Manifest::Action::Tracing
                                            ? trace_snapshot()
                                            : std::string(),
                             .inputs = {}},
                 nullptr));
      return;
    }

    // Waiting its turn, now.
    status_changed();

    std::optional<TraceLane> lane;
    if (Tracer* const tracer = g_tracer) {
      // The arrow leaves whatever asked for this output - an open, a source
      // change that dirtied it, a build copying it - and arrives at the
      // build's own row.
      lane = take_lane(output);
      if (launch.origin.has_value()) {
        tracer->flow_out(*launch.origin, "build", "build", build_id);
      }
      TraceArgs args;
      args.add("action", to_string(launch.command.action));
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
                    copy_output(FileSystemUtil::path_from_utf8(
                                    std::string_view(launch.command.text)
                                        .substr(k_generated_prefix.size())),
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
      finish_build(output, command, launch.attempt, build_id,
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
                [this, output, command, attempt = std::move(launch.attempt),
                 build_id, copied](BuildResult result) noexcept {
                  finish_build(output, command, attempt, build_id,
                               ingest(output, std::move(result), *copied));
                }),
        m_builds.get_token());
  }

  // Takes a row for @a output's build.
  // @pre There is a tracer.
  TraceLane take_lane(const std::filesystem::path& output) {
    const TraceLane lane = m_build_lanes.take(*g_tracer, ProcessInfo::self());
    const std::lock_guard lock(m_lane_mutex);
    m_busy_lanes.insert_or_assign(output, lane);
    return lane;
  }

  // The row @a output's build is being recorded on, if it has one.
  [[nodiscard]] std::optional<TraceLane> lane_of(
      const std::filesystem::path& output) {
    const std::lock_guard lock(m_lane_mutex);
    const auto it = m_busy_lanes.find(output);
    return it == m_busy_lanes.end() ? std::optional<TraceLane>()
                                    : std::optional(it->second);
  }

  // Hands @a output's row back for the next build to take. Called once its
  // span has been closed, so no other build can start one on that row first.
  void free_lane(const std::filesystem::path& output) {
    std::optional<TraceLane> lane;
    {
      const std::lock_guard lock(m_lane_mutex);
      if (const auto it = m_busy_lanes.find(output); it != m_busy_lanes.end()) {
        lane = it->second;
        m_busy_lanes.erase(it);
      }
    }
    if (lane.has_value()) {
      m_build_lanes.give_back(*lane);
    }
  }

  // Records the outcome of @a attempt, a build of @a output by @a ran, then
  // hands it to everything waiting on that attempt. @a build_id is 0 for one
  // left out of the trace. One abandoned records nothing, and those waiting
  // on it go on to the build started to replace it.
  // NOLINTNEXTLINE(misc-no-recursion): see launch_build.
  void finish_build(const std::filesystem::path& output,
                    const Command& ran,
                    const BuildCoordinator::AttemptPtr& attempt,
                    std::uint64_t build_id,
                    Outcome result) {
    bool abandoned = false;
    {
      const std::lock_guard lock(m_mutex);
      const auto attempts = m_attempts.find(output);
      abandoned = attempts != m_attempts.end() && attempts->second.abandoned;
      // Built for nobody, so it is up to its readers - told as it is
      // published - to show they still want it. Before it is published, so a
      // read of what it built counts.
      if (m_mode == BuildMode::predicted && !abandoned &&
          m_commands.contains(output) &&
          (attempts == m_attempts.end() || attempts->second.waiters == 0)) {
        m_unread_since.try_emplace(output, std::chrono::steady_clock::now());
      }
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
    // What saw the output before this build, and is out of date once it is
    // in place.
    std::vector<std::filesystem::path> saw_before;
    if (result.has_value()) {
      const LayoutLock layout(m_layout_mutex, this);
      bool declared = false;
      const auto built_at = std::chrono::file_clock::now();
      {
        const std::lock_guard lock(m_mutex);
        // Its rule may have left the manifest mid-build - or made its output
        // a directory where it was a file, or the other way about, which
        // what it built is not.
        const auto command = m_commands.find(output);
        declared =
            command != m_commands.end() &&
            command->second.directory_output == result->snapshot.has_value();
        if (declared) {
          if (command->second.action == Manifest::Action::Status) {
            auto report =
                std::make_shared<const std::string>(status_report_locked());
            result->size = report->size();
            if (m_cache != nullptr) {
              result->hash = BuildCache::hash(*report);
            }
            result->file = DirectoryTreeUtil::memory_file(
                std::move(report), std::chrono::file_clock::time_point());
          }
          add_reads(output, result->inputs);
          if (m_cache != nullptr) {
            // Before any waiter is released, so a build reading this output
            // finds the hash of what it read - for a directory output, which
            // has none, in each file of the snapshot published below.
            auto mtime = built_at;
            if (const std::optional<Snapshot>& snapshot = result->snapshot;
                snapshot.has_value()) {
              mtime = snapshot->taken;
            } else {
              m_hashes.insert_or_assign(output, result->hash);
            }
            if (!Manifest::is_report(command->second.action)) {
              keep = Keep{.command = command->second,
                          .inputs = result->inputs,
                          .mtime = mtime,
                          .invalidations_at_start =
                              m_attempts[output].invalidations_at_start};
            }
          }
          update_dependents(output, result->inputs);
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
    BuildCoordinator::AttemptPtr orphaned;
    std::error_code orphaned_error =
        std::make_error_code(std::errc::no_such_file_or_directory);
    std::string failure_report;
    {
      const std::lock_guard lock(m_mutex);
      // A failure that read nothing - one stopped, or that never got to run
      // its command - says nothing of what the output depends on, so keeps
      // the dependencies it had. Never cached: a failure is not kept.
      if (!abandoned) {
        if (!result.has_value() && m_commands.contains(output)) {
          add_reads(output, result.error().inputs);
          if (!result.error().inputs.empty()) {
            update_dependents(output, result.error().inputs);
          }
        }
        failure_report = record_outcome(output, ran, result);
      }
      // Only now it is in place, and under the lock that ends its being in
      // flight, so that a look at it finds it up to date or is taken here.
      if (result.has_value()) {
        if (auto saw = m_saw_out_of_date.extract(output); !saw.empty()) {
          saw_before.assign(saw.mapped().begin(), saw.mapped().end());
        }
      }
      m_active_builds.erase(output);
      const auto attempts = m_attempts.find(output);
      const bool waited_on =
          attempts != m_attempts.end() && attempts->second.next != nullptr;
      bool rebuild = false;
      if (!m_commands.contains(output)) {
        // Removed mid-build: nothing to record or rebuild, and whatever waits
        // on a next build never gets one.
        if (attempts != m_attempts.end()) {
          orphaned = std::move(attempts->second.next);
          m_attempts.erase(attempts);
        }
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
        // unless it was stopped, as the tree is going. An output whose first
        // build is running has no inputs recorded yet, so a change to them goes
        // unseen.
        const bool changed = m_stale.contains(output);
        const bool stopped =
            !result.has_value() &&
            result.error().error == std::errc::operation_canceled;
        // Nothing has changed since it started that a retry would see.
        if (m_mode == BuildMode::once && !abandoned && !changed && !stopped &&
            m_failures.contains(output)) {
          m_standing_failures.insert(output);
        }
        // A failed build stays stale, so a later open or input change retries -
        // unless its rule became a report's mid-build, which nobody builds.
        if (!result.has_value() &&
            !Manifest::is_report(m_commands.at(output).action)) {
          m_stale.insert(output);
        }
        rebuild = abandoned || waited_on ||
                  (changed && !stopped && rebuilds_unasked(output));
        if (!abandoned) {
          attempts->second.abandoned_in_a_row = 0;
        }
      }
      if (rebuild) {
        next = claim_build(output);
      }
    }
    // Before the release, so whoever opened the output can find it reported.
    // Finished, so no longer building, whatever happened.
    status_changed();
    if (!failure_report.empty() && m_on_build_failure) {
      m_on_build_failure(failure_report);
    }

    // A generated manifest's rules are in place too before anything waiting
    // on it - a lookup in its directory of outputs - is released.
    if (result.has_value()) {
      reload_after_build(output);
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

    const std::optional<TraceLane> lane =
        build_id != 0 ? lane_of(output) : std::nullopt;
    if (lane.has_value()) {
      TraceArgs args;
      args.add("result", result.has_value() ? std::string("ok")
                                            : result.error().error.message());
      g_tracer->end(*lane, "build", output, args);
      // Only now the span is closed may another build take this row.
      free_lane(output);
    }

    // Once nothing is held, as an unasked rebuild of one may start here.
    if (!saw_before.empty()) {
      invalidate(std::move(saw_before));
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
  void publish_snapshot(const std::filesystem::path& output,
                        const Snapshot& snapshot) {
    Snapshot previous;
    {
      const std::lock_guard lock(m_mutex);
      Snapshot& served = m_snapshots[output];
      previous = std::exchange(served, snapshot);
      m_baselines.erase(output);
    }
    if (!m_structure.status_sync(output).has_value()) {
      ensure_parent_directories(m_structure, output);
      m_structure.make_directory(output);
    }
    // Deepest first, so a directory is emptied before it goes.
    for (const auto& [path, file] : previous.files) {
      if (!snapshot.files.contains(path) &&
          m_structure.status_sync(output / path).has_value()) {
        m_structure.remove(output / path);
      }
    }
    for (const std::filesystem::path& path :
         std::views::reverse(previous.directories)) {
      if (!snapshot.directories.contains(path) &&
          m_structure.status_sync(output / path).has_value()) {
        m_structure.remove(output / path);
      }
    }
    // Parents first, as a set orders them.
    for (const std::filesystem::path& path : snapshot.directories) {
      if (!m_structure.status_sync(output / path).has_value()) {
        m_structure.make_directory(output / path);
      }
    }
    for (const auto& [path, file] : snapshot.files) {
      if (const auto before = previous.files.find(path);
          before != previous.files.end() && before->second.file == file.file) {
        continue;
      }
      m_structure.write_file(output / path, file.file, file.served);
    }
  }

  // Appends @a failure, of @a output, as a report gives it: a line saying what
  // failed and why, followed by what it wrote to standard error, indented. If
  // @a input_failing - the failed output it read still is - a copy of that
  // output gets the line alone, naming it, while a command's line names it as
  // well, beside its own reason.
  static void append_failure(std::string& report,
                             const std::filesystem::path& output,
                             const Failure& failure,
                             bool input_failing) {
    append_output(report, output);
    const bool blamed = input_failing && failure.failed_input.has_value();
    if (blamed && failure.copies_failed_input) {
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
    append_command(report, failure.command);
    report += '\n';
    append_indented(report, failure.standard_error);
  }

  // Appends that @a output is claimed by more than one rule, as a report gives
  // it: a line naming it, followed by each of @a claims, indented, as
  // `build.makebelieve:LINE: <rule>`, then what a pattern matched and, for a
  // rule that would make a directory of @a output a file, which.
  static void append_conflict(std::string& report,
                              const std::filesystem::path& output,
                              const std::vector<Claim>& claims) {
    append_output(report, output);
    report += " is claimed by more than one rule:\n";
    for (const Claim& claim : claims) {
      report +=
          std::format("    {}:{}: {}", FileSystemUtil::path_to_utf8(claim.file),
                      claim.line, claim.rule);
      const bool matched = !claim.matched.empty();
      const bool above = claim.command.output != output;
      if (matched || above) {
        report += " (";
        if (matched) {
          report += "matching ";
          report += FileSystemUtil::path_to_utf8(claim.matched);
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

  // Records how @a output's build by @a ran went, as @a result says: a success
  // clears any failure it had, a failure replaces it - unless the rule changed
  // mid-build, when it says nothing of the rule now. Returns the failure as
  // append_failure() gives it, for the build failure handler - one whose rule
  // changed included, as it did fail - and nothing for a success, for an
  // output whose rule went, or for a build stopped before it could finish,
  // which says nothing of the output.
  // @pre m_mutex is held, and the inputs of a failure hold what it read.
  std::string record_outcome(const std::filesystem::path& output,
                             const Command& ran,
                             const Outcome& result) {
    const auto command = m_commands.find(output);
    const bool current = command != m_commands.end() && command->second == ran;
    if (Manifest::is_report(ran.action) || result.has_value()) {
      if (current) {
        m_failures.erase(output);
        m_standing_failures.erase(output);
      }
      return {};
    }
    if (command == m_commands.end() ||
        result.error().error == std::errc::operation_canceled) {
      return {};
    }

    Failure failure{.command = ran,
                    .error = result.error().error,
                    .standard_error = result.error().standard_error,
                    .failed_input = std::nullopt,
                    .copies_failed_input = false};
    // A copy of an output copies that output; otherwise, every output it read
    // is among its inputs, those it opened through us added already.
    const std::optional<std::filesystem::path> copied =
        ran.action == Manifest::Action::Copy
            ? output_named_by(FileSystemUtil::path_from_utf8(ran.text))
            : std::nullopt;
    for (const Input& input : result.error().inputs) {
      if (const std::optional<std::filesystem::path> named =
              output_named_by(input.path);
          named.has_value() && *named != output && is_failing(*named)) {
        failure.failed_input = named;
        failure.copies_failed_input = named == copied;
        break;
      }
    }
    std::string report;
    append_failure(report, output, failure, failure.failed_input.has_value());
    if (current) {
      m_failures.insert_or_assign(output, std::move(failure));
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
      // Counted, and announced only if nothing is, without the layout lock,
      // which every build would otherwise queue on.
      {
        const std::lock_guard lock(m_mutex);
        if (m_status_outputs.empty()) {
          return;
        }
        ++m_status_version;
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
        // counted - there is nothing to bring up to date.
        if (m_status_outputs.empty() || m_status_announced ||
            m_status_written == m_status_version) {
          return;
        }
        // Before telling, so a read as it is told rearms it.
        m_status_announced = true;
      }
      if (const std::function<void()> hook = take_before_status_write()) {
        hook();
      }
      std::vector<std::filesystem::path> written;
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
  bool read_status(const std::filesystem::path& output) {
    const auto is_status = [&] {
      const auto command = m_commands.find(output);
      return command != m_commands.end() &&
             command->second.action == Manifest::Action::Status;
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
      behind = m_status_written != m_status_version;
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
  [[nodiscard]] std::vector<std::filesystem::path> write_status() {
    std::vector<std::filesystem::path> outputs;
    std::string report;
    {
      const std::lock_guard lock(m_mutex);
      // Up to date either way, so nothing waits on it.
      m_status_written = m_status_version;
      if (m_status_outputs.empty()) {
        return {};
      }
      report = status_report_locked();
    }
    for (const std::filesystem::path& output : m_status_outputs) {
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
    note_status_hash(report);
    // Outside m_mutex, as write_file notifies m_structure's subscribers.
    const auto now = std::chrono::file_clock::now();
    for (const std::filesystem::path& output : outputs) {
      m_structure.write_file(output, report, now);
    }
    return outputs;
  }

  // Keeps the hash of @a report as that of every `status` output, for a build
  // that reads one, as finish_build does for other outputs.
  void note_status_hash(const std::string& report) {
    if (m_cache == nullptr) {
      return;
    }
    const std::string hash = BuildCache::hash(report);
    const std::lock_guard lock(m_mutex);
    for (const std::filesystem::path& output : m_status_outputs) {
      m_hashes.insert_or_assign(output, hash);
    }
  }

  // The stamp of @a input, a path with nothing at it, or a directory listing
  // @a entries - or nothing if those could not be had.
  static std::optional<BuildCache::Input> stamp_listing_or_missing(
      const std::filesystem::path& input,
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
  static BuildCache::Input stamp_directory(const std::filesystem::path& input) {
    return BuildCache::Input{.path = input,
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
      const std::filesystem::path& path,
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
  [[nodiscard]] std::optional<BuildCache::Input> stamp_output(
      const std::filesystem::path& input,
      const std::string* hash,
      bool listed) const {
    const std::optional<std::filesystem::path> output = output_named_by(input);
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
  static std::optional<std::filesystem::path> output_named_by(
      const std::filesystem::path& input) {
    const std::string text = FileSystemUtil::path_to_utf8(input);
    if (text == "@") {
      return std::filesystem::path();
    }
    if (!text.starts_with(k_generated_prefix)) {
      return std::nullopt;
    }
    return FileSystemUtil::path_from_utf8(
        text.substr(k_generated_prefix.size()));
  }

  // The hash of what is served at the output path @a path - an output, or a
  // file in a directory output - or null if it has none.
  // @pre m_mutex is held.
  [[nodiscard]] const std::string* served_hash(
      const std::filesystem::path& path) const {
    if (const auto hash = m_hashes.find(path); hash != m_hashes.end()) {
      return &hash->second;
    }
    for (std::filesystem::path output = path.parent_path(); !output.empty();
         output = output.parent_path()) {
      if (const auto snapshot = m_snapshots.find(output);
          snapshot != m_snapshots.end()) {
        const auto file =
            snapshot->second.files.find(path.lexically_relative(output));
        return file == snapshot->second.files.end() || file->second.hash.empty()
                   ? nullptr
                   : &file->second.hash;
      }
    }
    return nullptr;
  }

  // Whether nothing has invalidated @a output since the build @a keep describes
  // started.
  // @pre m_mutex is held.
  [[nodiscard]] bool is_current(const std::filesystem::path& output,
                                const Keep& keep) const {
    const auto invalidations = m_invalidations.find(output);
    return (invalidations == m_invalidations.end()
                ? 0
                : invalidations->second) == keep.invalidations_at_start;
  }

  // Keeps @a output's build, @a built, in the cache - handing it the file the
  // runner left, if there is one. If something invalidated it since it
  // started, this leaves the cache alone, as whatever did so drops the
  // output's record itself, and may since have been followed by a newer build
  // whose record this must not touch. If an input it read cannot be stamped,
  // the output is left with no record.
  void keep_in_cache(const std::filesystem::path& output,
                     Built& built,
                     const Keep& keep) {
    std::vector<BuildCache::Input> stamps;
    // The hash of each output it read that has one, as served.
    std::map<std::filesystem::path, std::string> hashes;
    bool keepable = true;
    {
      const std::lock_guard lock(m_mutex);
      if (!is_current(output, keep)) {
        return;
      }
      for (const Input& input : keep.inputs) {
        if (const std::optional<std::filesystem::path> read =
                output_named_by(input.path)) {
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
        for (const std::filesystem::path& path : built.snapshot->directories) {
          entries.push_back(BuildCache::Entry{.path = path});
          contents.push_back(nullptr);
        }
        for (const auto& [path, file] : built.snapshot->files) {
          entries.push_back(BuildCache::Entry{
              .path = path,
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
  void forget_in_cache(const std::vector<std::filesystem::path>& outputs) {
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

  // What restore_from_cache works out as it goes.
  struct Restoring {
    // Every record, by the output it is of.
    std::map<std::filesystem::path, const BuildCache::Record*> records;
    // The rules in force.
    std::map<std::filesystem::path, Command> commands;
    // Whether each output's record holds, worked out once each.
    enum class Check : std::uint8_t { checking, holds, stale };
    std::map<std::filesystem::path, Check> checked;
    // The content of every output whose record holds, opened, and its size -
    // or, for a directory output, what it holds.
    std::map<std::filesystem::path,
             std::pair<std::shared_ptr<const OpenedFile>, std::size_t>>
        contents;
    std::map<std::filesystem::path, Snapshot> snapshots;
  };

  // The directory output in @a restoring that @a path - an output path - is,
  // or lies within, and the path within it (empty for itself), if there is
  // one.
  static std::optional<std::pair<std::filesystem::path, std::filesystem::path>>
  within_directory_output(const std::filesystem::path& path,
                          const Restoring& restoring) {
    for (std::filesystem::path output = path; !output.empty();
         output = output.parent_path()) {
      if (const auto command = restoring.commands.find(output);
          command != restoring.commands.end() &&
          command->second.directory_output) {
        return std::pair(output, output == path
                                     ? std::filesystem::path()
                                     : path.lexically_relative(output));
      }
    }
    return std::nullopt;
  }

  // What stamp_output would take of @a input once @a snapshot is served as
  // the directory output it lies within, at @a relative in it.
  static BuildCache::Input stamp_in_snapshot(
      const BuildCache::Input& input,
      const Snapshot& snapshot,
      const std::filesystem::path& relative) {
    if (const auto file = snapshot.files.find(relative);
        file != snapshot.files.end()) {
      return BuildCache::Input{.path = input.path,
                               .kind = BuildCache::Input::Kind::output,
                               .hash = file->second.hash};
    }
    if (!relative.empty() && !snapshot.directories.contains(relative)) {
      return BuildCache::Input{.path = input.path,
                               .kind = BuildCache::Input::Kind::missing};
    }
    if (!stamps_listing(input)) {
      return stamp_directory(input.path);
    }
    std::vector<TreeEntry> entries;
    for (const std::filesystem::path& path : snapshot.directories) {
      if (path.parent_path() == relative) {
        entries.push_back(
            TreeEntry{.name = path.filename(), .info = DirectoryInfo{}});
      }
    }
    for (const auto& [path, file] : snapshot.files) {
      if (path.parent_path() == relative) {
        entries.push_back(
            TreeEntry{.name = path.filename(), .info = FileInfo{}});
      }
    }
    return BuildCache::Input{.path = input.path,
                             .kind = BuildCache::Input::Kind::listing,
                             .hash = BuildCache::hash_entries(entries)};
  }

  // What the directory output @a record is of held when it was built, its
  // content opened from the cache - or nothing if any of that is missing.
  [[nodiscard]] std::optional<Snapshot> restored_snapshot(
      const BuildCache::Record& record) const {
    Snapshot snapshot{.files = {}, .directories = {}, .taken = record.mtime};
    for (const BuildCache::Entry& entry : record.entries) {
      if (entry.hash.empty()) {
        snapshot.directories.insert(entry.path);
        continue;
      }
      std::expected<std::shared_ptr<const OpenedFile>, std::error_code> file =
          m_cache->open(entry.hash);
      if (!file.has_value()) {
        return std::nullopt;
      }
      const std::expected<FileInfo, std::error_code> info = (*file)->stat();
      if (!info.has_value()) {
        return std::nullopt;
      }
      snapshot.files.emplace(
          entry.path,
          SnapshotFile{
              .written = entry.written,
              .written_size = static_cast<std::uintmax_t>(entry.written_size),
              .file = std::move(*file),
              .served = FileInfo{.size = info->size, .mtime = entry.mtime},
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
  bool record_holds(const std::filesystem::path& output,
                    Restoring& restoring) const {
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
  bool check_record(const std::filesystem::path& output,
                    Restoring& restoring) const {
    const auto record = restoring.records.find(output);
    const auto command = restoring.commands.find(output);
    if (record == restoring.records.end() ||
        command == restoring.commands.end() ||
        Manifest::is_report(command->second.action) ||
        record->second->command != command->second) {
      return false;
    }
    for (const BuildCache::Input& input : record->second->inputs) {
      if (const std::optional<std::filesystem::path> read =
              output_named_by(input.path)) {
        // Whatever is in a directory output is as it was, once that holds -
        // as nothing is served in it yet, its record says what will be.
        if (const auto within = within_directory_output(*read, restoring)) {
          const auto& [directory, relative] = *within;
          if (!record_holds(directory, restoring) ||
              stamp_in_snapshot(input, restoring.snapshots.at(directory),
                                relative) != input) {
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
      } else if (stamp_source(input.path, stamps_listing(input)) != input) {
        return false;
      }
    }
    if (command->second.directory_output) {
      std::optional<Snapshot> snapshot = restored_snapshot(*record->second);
      if (!snapshot.has_value()) {
        return false;
      }
      restoring.snapshots.emplace(output, std::move(*snapshot));
      return true;
    }
    std::expected<std::shared_ptr<const OpenedFile>, std::error_code> file =
        m_cache->open(record->second->hash);
    if (!file.has_value()) {
      return false;
    }
    const std::expected<FileInfo, std::error_code> info = (*file)->stat();
    if (!info.has_value()) {
      return false;
    }
    restoring.contents.emplace(output, std::pair(std::move(*file), info->size));
    return true;
  }

  // Serves every output whose cached build still holds as built, and - if
  // @a final - drops every other record: until then a record may yet be of an
  // output a generated manifest restored since declares. Called from the
  // constructor, with source changes held off.
  // Keeps, as m_baselines, what each directory output still declared but not
  // restored - its record in @a records does not hold, by @a restoring - held
  // when it was last built, so its next build can tell which files it left
  // as they were. Called before those records, and the content only they
  // name, are dropped: what is opened here reads on regardless.
  void keep_baselines(const std::vector<BuildCache::Record>& records,
                      const Restoring& restoring) {
    std::map<std::filesystem::path, Snapshot> baselines;
    for (const BuildCache::Record& record : records) {
      const std::filesystem::path& output = record.command.output;
      const auto command = restoring.commands.find(output);
      if (!record.command.directory_output ||
          restoring.snapshots.contains(output) ||
          command == restoring.commands.end() ||
          !command->second.directory_output) {
        continue;
      }
      if (std::optional<Snapshot> snapshot = restored_snapshot(record)) {
        baselines.emplace(output, std::move(*snapshot));
      }
    }
    const std::lock_guard lock(m_mutex);
    for (auto& [output, snapshot] : baselines) {
      if (!m_snapshots.contains(output)) {
        m_baselines.insert_or_assign(output, std::move(snapshot));
      }
    }
  }

  void restore_from_cache(bool final) {
    std::vector<BuildCache::Record> records;
    try {
      records = m_cache->records();
    } catch (...) {
      return;  // as if empty: everything builds afresh
    }
    Restoring restoring;
    for (const BuildCache::Record& record : records) {
      restoring.records.emplace(record.command.output, &record);
    }
    {
      const std::lock_guard lock(m_mutex);
      restoring.commands = m_commands;
    }

    std::vector<std::filesystem::path> dropped;
    {
      const LayoutLock layout(m_layout_mutex, this);
      for (const BuildCache::Record& record : records) {
        const std::filesystem::path& output = record.command.output;
        if (!record_holds(output, restoring)) {
          if (final) {
            dropped.push_back(output);
          }
          continue;
        }
        if (const std::lock_guard lock(m_mutex); !m_stale.contains(output)) {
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
        m_stale.erase(output);
        if (!record.command.directory_output) {
          m_hashes.insert_or_assign(output, record.hash);
        }
        std::vector<Input> inputs;
        inputs.reserve(record.inputs.size());
        for (const BuildCache::Input& input : record.inputs) {
          inputs.emplace_back(input.path, stamps_listing(input));
        }
        update_dependents(output, inputs);
      }
    }
    if (!final) {
      return;
    }
    keep_baselines(records, restoring);
    try {
      m_cache->forget(dropped);
      m_cache->collect_garbage();
    } catch (...) {  // NOLINT(bugprone-empty-catch): best-effort, as above
    }
  }

  // Whether a generated manifest not in @a imported can now be read, adding
  // each such one to it.
  bool restored_generated(std::set<std::filesystem::path>& imported) {
    std::set<std::filesystem::path> outputs;
    {
      const std::lock_guard lock(m_mutex);
      outputs = m_generated_outputs;
    }
    bool any = false;
    for (const std::filesystem::path& output : outputs) {
      if (!imported.contains(output) && read_generated(output).has_value()) {
        imported.insert(output);
        any = true;
      }
    }
    return any;
  }

  // Refreshes the reverse index for @a output to @a inputs: drops the output
  // from its previous inputs' dependent sets and adds it to the new ones.
  // @pre m_mutex is held.
  void update_dependents(const std::filesystem::path& output,
                         const std::vector<Input>& inputs) {
    const std::optional<Path> reader =
        inputs.empty() ? m_dependency_paths.find(output)
                       : std::optional(m_dependency_paths.intern(output));
    if (!reader.has_value()) {
      return;
    }
    const auto previous = m_dependencies.find(*reader);
    if (previous != m_dependencies.end()) {
      for (const Path key : previous->second) {
        const auto it = m_dependents.find(key);
        if (it != m_dependents.end()) {
          it->second.erase(*reader);
          if (it->second.empty()) {
            m_dependents.erase(it);
          }
        }
      }
      m_dependencies.erase(previous);
    }
    std::vector<Path> keys;
    keys.reserve(inputs.size());
    for (const Input& input : inputs) {
      if (input.path.has_root_path()) {
        continue;
      }
      const Path key =
          m_dependency_paths.intern(FileSystemUtil::path_key(input.path));
      auto [read, inserted] =
          m_dependents[key].try_emplace(*reader, input.listed);
      if (inserted) {
        keys.push_back(key);
      } else {
        read->second = read->second || input.listed;
      }
    }
    if (!keys.empty()) {
      m_dependencies.emplace(*reader, std::move(keys));
    }
  }

  // Adds to @a into every output that depends on what is at @a path: on its
  // entries alone, if @a entries_only, as a change to them leaves the rest
  // of what is there alone - so only one that listed it - or else on
  // anything about it. @pre m_mutex is held.
  void add_dependents(std::vector<std::filesystem::path>& into,
                      const std::filesystem::path& path,
                      bool entries_only) const {
    const auto key = m_dependency_paths.find(FileSystemUtil::path_key(path));
    if (!key.has_value()) {
      return;
    }
    if (const auto readers = m_dependents.find(*key);
        readers != m_dependents.end()) {
      for (const auto& [reader, listed] : readers->second) {
        if (listed || !entries_only) {
          into.push_back(reader.native());
        }
      }
    }
  }

  // Adds readers of @a path or anything beneath it. The pool also contains
  // ancestors of indexed inputs, so a miss excludes the whole subtree.
  // @pre m_mutex is held.
  void add_subtree_dependents(std::vector<std::filesystem::path>& into,
                              const std::filesystem::path& path) const {
    const auto key = m_dependency_paths.find(FileSystemUtil::path_key(path));
    if (!key.has_value()) {
      return;
    }
    for (auto it = m_dependents.lower_bound(*key);
         it != m_dependents.end() && it->first.is_within(*key); ++it) {
      for (const auto& [reader, listed] : it->second) {
        into.push_back(reader.native());
      }
    }
  }

  // Adds to @a into every output that depends on something @a diff changes,
  // whose paths are as inputs name them: source paths, or `@/` and an output.
  // @pre m_mutex is held.
  void add_affected(std::vector<std::filesystem::path>& into,
                    const DirectoryTreeDiff& diff) const {
    for (const std::filesystem::path& path : diff.changed_paths) {
      add_dependents(into, path, false);
    }
    for (const std::filesystem::path& path : diff.changed_listings) {
      add_dependents(into, path, true);
    }
    for (const std::filesystem::path& path : diff.changed_subtrees) {
      add_subtree_dependents(into, path);
    }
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
  void add_reads(const std::filesystem::path& output,
                 std::vector<Input>& inputs) const {
    if (const auto active = m_active_builds.find(output);
        active != m_active_builds.end()) {
      for (const auto& [path, listed] : active->second.reads) {
        inputs.emplace_back(path.native(), listed);
      }
      merge_inputs(inputs);
    }
  }

  // Rereads the manifest and applies its rules, or reports why it cannot and
  // keeps serving the current ones. @pre The gate is held.
  // NOLINTNEXTLINE(misc-no-recursion): see reload_after_build.
  void reload_manifest() {
    accept_manifest(load_manifest(
        m_source,
        [this](const std::filesystem::path& output) {
          return read_generated(output);
        },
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
    std::map<std::filesystem::path, std::string> texts =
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
    // before a hold is in place.
    hold_generated(generated);
    m_generated_texts = std::move(texts);
    set_rules(std::move(*rules));
  }

  // Makes lookups of, and in, each directory of outputs in @a generated wait
  // for the manifest that fills it, and only those: and has each such manifest
  // rebuilt as soon as anything it reads changes, so its rules follow.
  // @pre The gate is held.
  void hold_generated(const std::vector<LoadedManifest::Generated>& generated) {
    std::map<std::pair<std::filesystem::path, std::filesystem::path>,
             Subscription>
        holds;
    std::set<std::filesystem::path> outputs;
    for (const LoadedManifest::Generated& one : generated) {
      outputs.insert(one.output);
      std::pair key(one.prefix, one.output);
      if (holds.contains(key)) {
        continue;
      }
      if (auto kept = m_generated_holds.extract(key); !kept.empty()) {
        holds.insert(std::move(kept));
      } else {
        holds.emplace(key, hold_lookups(one.prefix, one.output, true));
      }
    }
    m_generated_holds = std::move(holds);
    const std::lock_guard lock(m_mutex);
    m_materialized.insert(outputs.begin(), outputs.end());
    m_generated_outputs = std::move(outputs);
  }

  // The text of the generated manifest @a output, if it is up to date and its
  // last build succeeded.
  [[nodiscard]] std::optional<std::string> read_generated(
      const std::filesystem::path& output) {
    {
      const std::lock_guard lock(m_mutex);
      if (!m_commands.contains(output) || m_stale.contains(output) ||
          m_active_builds.contains(output) || m_failures.contains(output)) {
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
  // built: at once, if nothing holds the gate, or else once whatever does
  // lets go of it. Applying the rules may start a build that finishes here,
  // on this thread, and comes back to this - but then with the gate held, so
  // it only asks for a reload once the reload under way is done, and ends.
  // NOLINTNEXTLINE(misc-no-recursion): as above
  void reload_after_build(const std::filesystem::path& output) {
    {
      const std::lock_guard lock(m_mutex);
      if (!m_generated_outputs.contains(output)) {
        return;
      }
    }
    if (GateHeld::holds(this)) {
      m_reload_pending = true;
      return;
    }
    const std::lock_guard lock(m_gate->mutex);
    if (!m_gate->open) {
      return;
    }
    const GateHeld held(this);
    reload_manifest();
    run_pending_reloads();
  }

  // Reloads the manifest for each generated manifest built while the gate was
  // held, until none was. @pre The gate is held.
  // NOLINTNEXTLINE(misc-no-recursion): see reload_after_build.
  void run_pending_reloads() {
    while (m_reload_pending.exchange(false)) {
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
    return std::ranges::any_of(m_manifest_files,
                               [&](const std::filesystem::path& file) {
                                 return diff.changes(file);
                               }) ||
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

  // Brings the declared outputs in line with @a commands: a new rule's output
  // appears unbuilt, a removed rule's output disappears, and an output whose
  // command changed goes stale (rebuilt unasked if opened, see
  // rebuilds_unasked()). Outputs whose rule is unchanged keep their built
  // content, unless they read one that was added, removed or changed.
  //
  // A path that more than one rule claims is shown, with its placeholder, but
  // has no command: it is removed as an output, if it was one, and added again
  // once only one rule claims it.
  // NOLINTNEXTLINE(misc-no-recursion): see reload_after_build.
  void apply_rules(Expansion expansion) {
    const std::map<std::filesystem::path, Command>& commands =
        expansion.commands;
    std::vector<std::filesystem::path> removed;
    std::vector<std::filesystem::path> added;
    std::vector<std::filesystem::path> changed;
    // Paths that more than one rule claims now, but did not before; and those
    // that more than one did, but none does now.
    std::vector<std::filesystem::path> now_conflicting;
    std::vector<std::filesystem::path> unclaimed;
    // Each conflict that is new, or claimed by different rules than before,
    // as append_conflict() gives it, for the failure handler.
    std::vector<std::string> conflict_reports;
    // Outputs that were not `status` outputs before, but are now.
    std::vector<std::filesystem::path> now_status;
    // Directories of outputs that may come or go with the outputs that do,
    // mapped to whether each was there before; then only those that did.
    std::map<std::filesystem::path, bool> directories;
    // What a `status` output that is new shows from the start.
    std::string report;
    // Outputs that were a file but are now a directory, or the other way
    // about: removed, and added again as what they are now.
    std::vector<std::filesystem::path> reshaped;

    // Before the directory outputs they hold appear, so nothing looks inside
    // one before its hold is in place; and each of those that went is let go
    // once it has.
    std::map<std::filesystem::path, Subscription> released;
    for (const auto& [output, command] : commands) {
      if (command.directory_output && !m_directory_holds.contains(output)) {
        m_directory_holds.emplace(output, hold_lookups(output, output));
      }
    }
    for (auto it = m_directory_holds.begin(); it != m_directory_holds.end();) {
      const auto command = commands.find(it->first);
      if (command == commands.end() || !command->second.directory_output) {
        released.insert(m_directory_holds.extract(it++));
      } else {
        ++it;
      }
    }
    {
      const LayoutLock layout(m_layout_mutex, this);
      {
        const std::lock_guard lock(m_mutex);
        for (const auto& [output, command] : m_commands) {
          if (!commands.contains(output)) {
            removed.push_back(output);
          }
        }
        for (const auto& [output, command] : commands) {
          const auto it = m_commands.find(output);
          if (it == m_commands.end()) {
            added.push_back(output);
            // Nobody builds a `status` output, so it is never stale.
            if (command.action == Manifest::Action::Status) {
              now_status.push_back(output);
            } else {
              m_stale.insert(output);
            }
            if (builds_everything() && !Manifest::is_report(command.action)) {
              m_materialized.insert(output);
              // Invalidated below, which builds it as it is now materialized.
              changed.push_back(output);
            }
          } else if (it->second.directory_output != command.directory_output) {
            removed.push_back(output);
            added.push_back(output);
            reshaped.push_back(output);
          } else if (it->second != command) {
            // A failure of what it used to run says nothing of what it runs
            // now; one that is watched rebuilds at once, showing as building.
            m_failures.erase(output);
            m_standing_failures.erase(output);
            if (command.action == Manifest::Action::Status) {
              // Built by nobody: it holds the report from now on.
              m_stale.erase(output);
              m_materialized.erase(output);
              m_unread_since.erase(output);
              now_status.push_back(output);
            } else {
              // A report's output was never treated as opened.
              if (builds_everything() && !Manifest::is_report(command.action)) {
                m_materialized.insert(output);
              }
              changed.push_back(output);
            }
          }
        }
        for (const std::filesystem::path& output : removed) {
          m_stale.erase(output);
          m_materialized.erase(output);
          m_unread_since.erase(output);
          m_hashes.erase(output);
          m_failures.erase(output);
          m_standing_failures.erase(output);
          m_snapshots.erase(output);
          m_baselines.erase(output);
          ++m_invalidations[output];
          // A build under way keeps its attempts until it finishes, which
          // settles whatever waits on them.
          if (!m_active_builds.contains(output)) {
            m_attempts.erase(output);
          }
          update_dependents(output, {});
        }
        // Unbuilt as what it is now.
        for (const std::filesystem::path& output : reshaped) {
          m_stale.insert(output);
          if (builds_everything()) {
            m_materialized.insert(output);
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
          if (!commands.contains(output) &&
              !expansion.conflicts.contains(output)) {
            unclaimed.push_back(output);
          }
        }
        m_commands = commands;
        m_conflicts = std::move(expansion.conflicts);
        m_status_outputs.clear();
        for (const auto& [output, command] : m_commands) {
          if (command.action == Manifest::Action::Status) {
            m_status_outputs.push_back(output);
          }
        }
        if (!now_status.empty()) {
          report = status_report_locked();
          if (m_cache != nullptr) {
            const std::string hash = BuildCache::hash(report);
            for (const std::filesystem::path& output : m_status_outputs) {
              m_hashes.insert_or_assign(output, hash);
            }
          }
        }
      }

      for (const std::vector<std::filesystem::path>* outputs :
           {&removed, &added, &now_conflicting, &unclaimed}) {
        for (const std::filesystem::path& output : *outputs) {
          for (std::filesystem::path directory = output.parent_path();
               !directory.empty(); directory = directory.parent_path()) {
            directories.try_emplace(
                directory, m_structure.status_sync(directory).has_value());
          }
        }
      }

      // Removals first, so a new output can take the place of a directory that
      // only removed outputs occupied. A `status` output holds what it shows
      // from the start, never a placeholder. A conflict keeps its place, but
      // not what it was built as.
      for (const std::filesystem::path& output : removed) {
        if (!m_conflicts.contains(output)) {
          remove_with_empty_parents(m_structure, output);
        }
      }
      for (const std::filesystem::path& output : unclaimed) {
        remove_with_empty_parents(m_structure, output);
      }
      for (const std::filesystem::path& output : added) {
        ensure_parent_directories(m_structure, output);
        // A directory output is an empty directory until it is built - and
        // looks inside it wait for that.
        if (commands.at(output).directory_output) {
          if (!m_structure.status_sync(output).has_value()) {
            m_structure.make_directory(output);
          }
          continue;
        }
        m_structure.write_file(output, std::ranges::contains(now_status, output)
                                           ? std::string_view(report)
                                           : k_placeholder_content);
      }
      for (const std::filesystem::path& output : now_conflicting) {
        ensure_parent_directories(m_structure, output);
        m_structure.write_file(output, k_placeholder_content);
      }
      for (const std::filesystem::path& output : now_status) {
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
      const auto came_or_went = [&](const std::filesystem::path& path) {
        outputs_changed.changed_subtrees.insert(as_input(path));
        outputs_changed.changed_listings.insert(as_input(path.parent_path()));
      };
      for (const std::vector<std::filesystem::path>* outputs :
           {&removed, &added, &now_conflicting, &unclaimed}) {
        std::ranges::for_each(*outputs, came_or_went);
      }
      for (const std::filesystem::path& output : now_status) {
        outputs_changed.changed_paths.insert(as_input(output));
      }
      for (const auto& [directory, existed] : directories) {
        came_or_went(directory);
      }
      const std::lock_guard lock(m_mutex);
      add_affected(changed, outputs_changed);
    }

    forget_in_cache(removed);

    // One that was there before, and holds the report now, changed.
    std::erase_if(now_status, [&](const std::filesystem::path& output) {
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
    if (diff.everything_dirty || changes_manifest(diff)) {
      reload_manifest();
    } else if (changes_pattern_directory(diff)) {
      apply_rules(expand_rules(m_source, m_rules));
    }

    std::vector<std::filesystem::path> affected;
    {
      const std::lock_guard lock(m_mutex);
      if (diff.everything_dirty) {
        // Which inputs changed is unknown, so every output might be stale.
        affected.reserve(m_commands.size());
        for (const auto& [output, command] : m_commands) {
          affected.push_back(output);
        }
      } else {
        add_affected(affected, diff);
      }
    }
    invalidate(std::move(affected));
  }

  // Abandons the build under way of @a output, which just went stale, adding
  // its attempt to @a stopping - unless nothing waits on it, nor on the build
  // after it, or k_max_abandoned_in_a_row before it were, when it finishes
  // and is rebuilt as any build gone stale is. Returns whether it is
  // abandoned, as one already abandoned is.
  // @pre m_mutex is held, and @a output is in flight.
  bool abandon_locked(const std::filesystem::path& output,
                      std::vector<BuildCoordinator::AttemptPtr>& stopping) {
    Attempts& attempts = m_attempts[output];
    if (attempts.abandoned) {
      return true;
    }
    if (attempts.current == nullptr ||
        Manifest::is_report(m_commands.at(output).action) ||
        attempts.abandoned_in_a_row >= k_max_abandoned_in_a_row ||
        attempts.waiters == 0) {
      return false;
    }
    attempts.abandoned = true;
    ++attempts.abandoned_in_a_row;
    stopping.push_back(attempts.current);
    return true;
  }

  // Gives each of @a outputs that is still there a new mtime, which tells
  // subscribers it changed - and anything looking at it, by its mtime - as
  // rewriting a file would, though its content waits for its next build.
  // @pre No lock of the tree's is held, as subscribers are told here.
  void touch(const std::vector<std::filesystem::path>& outputs) {
    if (outputs.empty()) {
      return;
    }
    const auto now = std::chrono::file_clock::now();
    const LayoutLock layout(m_layout_mutex, this);
    // A directory output's readers read the files in it.
    std::vector<std::filesystem::path> paths;
    {
      const std::lock_guard lock(m_mutex);
      for (const std::filesystem::path& output : outputs) {
        const auto snapshot = m_snapshots.find(output);
        if (snapshot == m_snapshots.end()) {
          paths.push_back(output);
          continue;
        }
        for (const auto& [path, file] : snapshot->second.files) {
          paths.push_back(output / path);
        }
      }
    }
    for (const std::filesystem::path& path : paths) {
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
  void invalidate(std::vector<std::filesystem::path> outputs) {
    std::vector<std::filesystem::path> unasked;
    std::vector<std::filesystem::path> touched;
    std::vector<BuildCoordinator::AttemptPtr> abandoned;
    // Outputs that read each other must not loop.
    std::set<std::filesystem::path> seen;
    {
      const std::lock_guard lock(m_mutex);
      while (!outputs.empty()) {
        const std::filesystem::path output = std::move(outputs.back());
        outputs.pop_back();
        const auto command = m_commands.find(output);
        if (command == m_commands.end() || !seen.insert(output).second ||
            command->second.action == Manifest::Action::Status) {
          continue;
        }
        m_stale.insert(output);
        m_standing_failures.erase(output);
        ++m_invalidations[output];
        const bool abandons = m_active_builds.contains(output) &&
                              abandon_locked(output, abandoned);
        if (abandons || !rebuilds_unasked(output)) {
          // Even one whose build goes on: it may fail, and publish nothing. Not
          // one left unread too long, as its readers were told it changed
          // when the build they left unread was published.
          if (m_materialized.contains(output) && !unread_too_long(output)) {
            touched.push_back(output);
          }
        } else if (!m_active_builds.contains(output)) {
          // One in flight re-runs as it finishes, as it is stale.
          unasked.push_back(output);
        }
        if (command->second.directory_output) {
          // Whatever read anything inside it, as what changes there is not
          // known until it is built.
          add_subtree_dependents(outputs, as_input(output));
        } else {
          add_dependents(outputs, as_input(output), false);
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

    // Called only from within on_source_change, whose span is what the
    // rebuilds' arrows leave.
    const std::optional<TraceLane> origin =
        g_tracer != nullptr ? std::optional(g_tracer->here()) : std::nullopt;
    for (const std::filesystem::path& output : unasked) {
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

StatusSender BuildDirectoryTree::status(const std::filesystem::path& path,
                                        const OpenContext& context) const {
  return m_impl->status(path, context);
}

ListSender BuildDirectoryTree::ls(const std::filesystem::path& path,
                                  const OpenContext& context) const {
  return m_impl->ls(path, context);
}

std::expected<EntryInfo, std::error_code> BuildDirectoryTree::status_sync(
    const std::filesystem::path& path,
    const OpenContext& context) const {
  return m_impl->status_sync(path, context);
}

std::expected<std::vector<TreeEntry>, std::error_code>
BuildDirectoryTree::ls_sync(const std::filesystem::path& path,
                            const OpenContext& context) const {
  return m_impl->ls_sync(path, context);
}

Subscription BuildDirectoryTreeTestUtil::hold_lookups(
    const BuildDirectoryTree& tree,
    const std::filesystem::path& directory,
    const std::filesystem::path& output) {
  return tree.m_impl->hold_lookups(directory, output);
}

void BuildDirectoryTree::start() const {
  m_impl->start();
}

std::string BuildDirectoryTree::status_report() const {
  return m_impl->status_report();
}

OpenSender BuildDirectoryTree::open(const std::filesystem::path& path,
                                    const OpenContext& context) const {
  // Give the task a start scheduler before type erasure; inline leaves
  // continuations on whichever thread completes them.
  return stdexec::write_env(
      m_impl->open(path, context),
      stdexec::prop{stdexec::get_start_scheduler, stdexec::inline_scheduler{}});
}

Subscription BuildDirectoryTree::subscribe_to_changes(
    const std::function<void(const DirectoryTreeDiff&)>& callback) const {
  return m_impl->subscribe_to_changes(callback);
}

}  // namespace makebelieve
