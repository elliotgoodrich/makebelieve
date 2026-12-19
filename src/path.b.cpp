// SPDX-License-Identifier: MIT
// Use a fresh process per filter for comparable resident memory deltas.
#include "path.hpp"
#include "builddirectorytree.hpp"
#include "directorytreeutil.hpp"
#include "inmemorydirectorytree.hpp"

#include <benchmark/benchmark.h>
#include <boost_unordered.hpp>
#include <stdexec/execution.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <ranges>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>

#include <psapi.h>
#else
#include <unistd.h>
#endif

namespace {
using namespace makebelieve;

long long resident() {
#ifdef _WIN32
  PROCESS_MEMORY_COUNTERS counters{};
  if (!GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters))) {
    throw std::runtime_error("GetProcessMemoryInfo failed");
  }
  return static_cast<long long>(counters.WorkingSetSize);
#else
  long long total, pages;
  if (!(std::ifstream("/proc/self/statm") >> total >> pages)) {
    throw std::runtime_error("Cannot read resident memory");
  }
  return pages * sysconf(_SC_PAGESIZE);
#endif
}

void report_memory(benchmark::State& state, long long before) {
  const auto delta = static_cast<double>(resident() - before);
  state.counters["resident_delta_bytes"] = delta;
  state.counters["resident_bytes_per_item"] =
      delta / static_cast<double>(state.iterations());
}

constexpr std::size_t k_interner_width = 1000;
constexpr std::size_t k_interner_count = k_interner_width * k_interner_width;

enum class Probe { insert, reintern, hit, miss };

// Use the same filenames under many parents. Prepare the native strings
// before timing and visit every (parent, name) pair exactly once.
void interner(benchmark::State& state, Probe probe) {
  const Path root = Path("interner") / std::to_string(Path::component_count());
  std::vector<Path> parents;
  std::vector<PathString> names;
  for (std::size_t i = 0; i < k_interner_width; ++i) {
    parents.push_back(root / std::to_string(i));
    const std::string name = "source-" + std::to_string(i) + ".cpp";
    names.emplace_back(name.begin(), name.end());
  }
  // Keep the same live names for every implementation. Allocate the handles
  // before sampling memory and keep their backing array after clearing it.
  std::vector<Path> live(k_interner_count);
  const std::size_t before = Path::component_count();
  if (probe != Probe::insert) {
    std::size_t i = 0;
    for (const Path& parent : parents) {
      for (const PathString& name : names) {
        live[i++] = Path::intern(parent, name);
      }
    }
  }
  if (probe == Probe::miss) {
    for (PathString& name : names) {
      name.front() = 'b';
    }
  }

  const long long memory = resident();
  std::size_t index = 0;
  std::size_t found = 0;
  for (auto _ : state) {
    const Path& parent = parents[index / k_interner_width];
    const PathName name = names[index % k_interner_width];
    if (probe == Probe::insert) {
      live[index] = Path::intern(parent, name);
    } else if (probe == Probe::reintern) {
      Path result = Path::intern(parent, name);
      benchmark::DoNotOptimize(result);
    } else {
      found += Path::find(parent, name).has_value();
    }
    index = (index + 7919) % k_interner_count;
  }
  if (Path::component_count() != before + k_interner_count ||
      found != (probe == Probe::hit ? k_interner_count : 0)) {
    state.SkipWithError("Unexpected interner contents");
    return;
  }
  if (probe == Probe::insert) {
    report_memory(state, memory);
    const std::chrono::steady_clock::time_point start =
        std::chrono::steady_clock::now();
    live.clear();
    state.counters["release_ms"] = std::chrono::duration<double, std::milli>(
                                       std::chrono::steady_clock::now() - start)
                                       .count();
    state.counters["retained_bytes"] = static_cast<double>(resident() - memory);
    state.counters["retained_components"] =
        static_cast<double>(Path::component_count() - before);
  }
  state.SetItemsProcessed(state.iterations());
}

// Keep the root alive across batches of temporary directories. Include
// releasing each batch in the time and sample memory after the last one.
void temporary_paths(benchmark::State& state) {
  const Path root = Path("temporary") / std::to_string(Path::component_count());
  std::vector<PathString> names;
  std::vector<Path> files;
  files.reserve(k_interner_width);
  for (std::size_t i = 0; i < k_interner_width; ++i) {
    const std::string name = "source-" + std::to_string(i) + ".cpp";
    names.emplace_back(name.begin(), name.end());
  }
  const std::size_t before = Path::component_count();
  const long long memory = resident();
  std::size_t batch = 0;
  while (state.KeepRunningBatch(k_interner_width)) {
    const Path dir = root / std::to_string(batch++);
    for (const PathString& name : names) {
      files.push_back(Path::intern(dir, name));
    }
    files.clear();
  }
  state.counters["retained_bytes"] = static_cast<double>(resident() - memory);
  state.counters["retained_components"] =
      static_cast<double>(Path::component_count() - before);
  state.SetItemsProcessed(state.iterations());
}

void copy_path(benchmark::State& state) {
  const Path path = "source/library/detail/header.hpp";
  for (auto _ : state) {
    Path copy = path;
    benchmark::DoNotOptimize(copy);
  }
}

// Run one batch per fixture so every output is built exactly once. Batch
// accounting makes the reported time the cost of one output, including its
// dependency records. Only the in-process runner and tree are involved.
constexpr std::int64_t k_outputs = 2048;

void dependencies(benchmark::State& state) {
  const auto headers = static_cast<std::size_t>(state.range(0));
  InMemoryDirectoryTree source;
  std::vector<Input> inputs;
  for (std::size_t i = 0; i < headers; ++i) {
    inputs.emplace_back("thirdparty/library/include/private/detail/header-" +
                        std::to_string(i) + ".hpp");
  }
  std::string manifest;
  std::vector<Path> names;
  for (std::size_t i = 0; i < k_outputs; ++i) {
    const auto name =
        "debug/compiler/objects/source-" + std::to_string(i) + ".o";
    manifest += "@/" + name + " = run build %out\n";
    names.emplace_back(name);
  }
  source.write_file("build.makebelieve", manifest);
  BuildDirectoryTree tree(source, [&](Command) -> BuildSender {
    return stdexec::just(BuildResult(
        BuildOutput{.content = std::string("x"), .inputs = inputs}));
  });
  const auto before = resident();
  std::size_t bytes = 0;
  while (state.KeepRunningBatch(k_outputs)) {
    for (const Path& name : names) {
      bytes += DirectoryTreeUtil::wait_read(
                   DirectoryTreeUtil::read_whole(tree, name))
                   .value()
                   .size();
    }
  }
  if (bytes != k_outputs) {
    state.SkipWithError("Incorrect build output");
    return;
  }
  report_memory(state, before);
  state.SetItemsProcessed(state.iterations());
}

constexpr std::size_t k_groups = 1024;
constexpr std::size_t k_width = 64;
constexpr std::size_t k_files = k_groups * k_width;

// Construct the request set outside both timing and memory measurements.
struct Requests {
  Path base{"generated/東京/compiler/debug/objects"};
  std::vector<Path> dirs;
  std::vector<Path> files;

  Requests() {
    for (std::size_t i = 0; i < k_groups; ++i) {
      dirs.push_back(base / ("package-" + std::to_string(i)));
      for (std::size_t j = 0; j < k_width; ++j) {
        files.push_back(dirs.back() / ("source-" + std::to_string(j) + ".obj"));
      }
    }
  }

  void populate(InMemoryDirectoryTree& tree) const {
    std::vector<Path> parents;
    for (Path at = base; !at.empty(); at = at.parent()) {
      parents.push_back(at);
    }
    for (const Path& parent : std::views::reverse(parents)) {
      tree.make_directory(parent);
    }
    for (const Path& dir : dirs) {
      tree.make_directory(dir);
    }
    for (const Path& file : files) {
      tree.write_file(file, "x");
    }
  }
};

// Model the Path-to-index tables in the manifest and dependency graph.
// Misses use other interned names so neither case measures path parsing.
void index_lookup(benchmark::State& state) {
  const Requests requests;
  boost::unordered_flat_map<Path, std::size_t> by_name;
  std::vector<Path> probes;
  probes.reserve(k_files);
  const bool hit = state.range(0) != 0;
  for (std::size_t i = 0; i < k_files; ++i) {
    const Path file = requests.files[i];
    by_name.emplace(file, i);
    probes.push_back(hit ? file : file / "missing");
  }
  std::size_t index = 0;
  std::int64_t found = 0;
  for (auto _ : state) {
    found += by_name.contains(probes[index]);
    index = (index + 7919) % k_files;
  }
  if (found != (hit ? state.iterations() : 0)) {
    state.SkipWithError("Incorrect lookup count");
    return;
  }
  state.SetItemsProcessed(state.iterations());
}

void populate(benchmark::State& state) {
  const Requests requests;
  const auto before = resident();
  InMemoryDirectoryTree tree;
  while (state.KeepRunningBatch(k_files)) {
    requests.populate(tree);
  }
  report_memory(state, before);
  state.SetItemsProcessed(state.iterations());
}

void status(benchmark::State& state) {
  const Requests requests;
  InMemoryDirectoryTree tree;
  requests.populate(tree);
  std::size_t index = 0;
  std::int64_t hits = 0;
  for (auto _ : state) {
    hits += tree.status_sync(requests.files[index]).has_value();
    index = (index + 7919) % k_files;
  }
  if (hits != state.iterations()) {
    state.SkipWithError("Incorrect status count");
    return;
  }
  state.SetItemsProcessed(hits);
}

void list(benchmark::State& state) {
  const Requests requests;
  InMemoryDirectoryTree tree;
  requests.populate(tree);
  std::size_t index = 0;
  std::size_t entries = 0;
  for (auto _ : state) {
    entries += tree.ls_sync(requests.dirs[index]).value().size();
    index = (index + 31) % k_groups;
  }
  if (entries != static_cast<std::size_t>(state.iterations()) * k_width) {
    state.SkipWithError("Incorrect listing count");
    return;
  }
  state.SetItemsProcessed(state.iterations());
}

void remove_subtrees(benchmark::State& state) {
  const Requests requests;
  const auto before = resident();
  InMemoryDirectoryTree tree;
  requests.populate(tree);
  while (state.KeepRunningBatch(k_groups)) {
    for (const Path& dir : requests.dirs) {
      tree.remove(dir);
    }
  }
  if (!tree.ls_sync(requests.base).value().empty()) {
    state.SkipWithError("Subtrees remain after removal");
    return;
  }
  // Residual process memory relative to before population, not bytes freed.
  state.counters["after_remove_delta_bytes"] =
      static_cast<double>(resident() - before);
  state.SetItemsProcessed(state.iterations());
}

BENCHMARK_CAPTURE(interner, insert, Probe::insert)
    ->Iterations(k_interner_count)
    ->MeasureProcessCPUTime();
BENCHMARK_CAPTURE(interner, reintern, Probe::reintern)
    ->Iterations(k_interner_count)
    ->MeasureProcessCPUTime();
BENCHMARK_CAPTURE(interner, hit, Probe::hit)
    ->Iterations(k_interner_count)
    ->MeasureProcessCPUTime();
BENCHMARK_CAPTURE(interner, miss, Probe::miss)
    ->Iterations(k_interner_count)
    ->MeasureProcessCPUTime();
BENCHMARK(temporary_paths)
    ->Iterations(k_interner_count)
    ->MeasureProcessCPUTime();
BENCHMARK(copy_path)->Iterations(20'000'000)->MeasureProcessCPUTime();
// Every thread updates the same reference count.
BENCHMARK(copy_path)->Iterations(2'000'000)->Threads(8)->UseRealTime();
BENCHMARK(dependencies)
    ->ArgName("headers")
    ->Arg(0)
    ->Arg(1)
    ->Arg(10)
    ->Arg(128)
    ->Arg(1000)
    ->Iterations(k_outputs)
    ->MeasureProcessCPUTime()
    ->Unit(benchmark::kMicrosecond);
BENCHMARK(index_lookup)
    ->ArgName("hit")
    ->Arg(0)
    ->Arg(1)
    ->Iterations(k_files * 64)
    ->MeasureProcessCPUTime();
BENCHMARK(populate)->Iterations(k_files)->MeasureProcessCPUTime();
BENCHMARK(status)->Iterations(k_files * 8)->MeasureProcessCPUTime();
// Each thread has its own tree, but they share every path.
BENCHMARK(status)->Iterations(k_files * 8)->Threads(8)->UseRealTime();
BENCHMARK(list)->Iterations(k_files)->MeasureProcessCPUTime();
BENCHMARK(remove_subtrees)->Iterations(k_groups)->MeasureProcessCPUTime();

}  // namespace
