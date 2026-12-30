// SPDX-License-Identifier: MIT
#include "manifest.hpp"

#include "buildmode.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <filesystem>
#include <format>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using makebelieve::Path;

using makebelieve::BuildMode;

using Action = makebelieve::Manifest::Action;

struct ActionName {
  Action action;
  std::string_view name;
};

class ManifestAction : public testing::TestWithParam<ActionName> {};

TEST_P(ManifestAction, ConvertsInBothDirections) {
  const auto& [action, name] = GetParam();
  EXPECT_EQ(makebelieve::Manifest::action_name(action), name);
  EXPECT_EQ(makebelieve::Manifest::parse_action(name), action);
}

INSTANTIATE_TEST_SUITE_P(Actions,
                         ManifestAction,
                         testing::Values(ActionName{Action::Run, "run"},
                                         ActionName{Action::Capture, "capture"},
                                         ActionName{Action::Copy, "copy"},
                                         ActionName{Action::Tracing, "tracing"},
                                         ActionName{Action::Status, "status"}));

TEST(ManifestActions, RejectsUnknownName) {
  EXPECT_EQ(makebelieve::Manifest::parse_action("unknown"), std::nullopt);
}

// The rule a case expects, spelled with string_views so cases stay literals.
struct ExpectedRule {
  std::string_view output;
  Action action;
  std::string_view command;
  // For a pattern rule, its source pattern without any `@/`.
  std::string_view source = {};
  bool over_outputs = false;
};

TEST(ManifestPaths, PortableCopyPathsPreserveFilenameCharacters) {
  const auto manifest = makebelieve::Manifest::parse(
      "@/out/dir/file = copy data/dir/file\n"
      "@/out\\dir/other = copy data\\dir/other\n");
  ASSERT_TRUE(manifest.errors().empty()) << manifest.errors()[0].message;
  ASSERT_EQ(manifest.rules().size(), 2U);
  const auto& first = manifest.rules()[0];
  const auto& second = manifest.rules()[1];
  EXPECT_EQ(first.output, Path("out/dir/file"));
  EXPECT_EQ(first.command, "data/dir/file");
#ifdef _WIN32
  EXPECT_EQ(second.output, Path("out/dir/other"));
  EXPECT_EQ(second.command, "data/dir/other");
#else
  EXPECT_EQ(second.output, Path("out\\dir/other"));
  EXPECT_EQ(second.command, "data\\dir/other");
#endif
}

TEST(ManifestUnicode, ParsesCopyAndGeneratedImportPaths) {
  const auto manifest = makebelieve::Manifest::parse(
      "@/caf\xc3\xa9.txt = copy sources/\xe6\x9d\xb1.txt\n"
      "@/\xf0\x9f\x8c\x8d.makebelieve = copy extra.makebelieve\n"
      "@/caf\xc3\xa9/ = import @/\xf0\x9f\x8c\x8d.makebelieve\n"
      "    %cwd = sources/\xe6\x9d\xb1/\n");
  ASSERT_TRUE(manifest.errors().empty()) << manifest.errors()[0].message;
  ASSERT_EQ(manifest.rules().size(), 2U);
  EXPECT_EQ(manifest.rules()[0].output, Path("caf\u00e9.txt"));
  EXPECT_EQ(manifest.rules()[0].command, "sources/\xe6\x9d\xb1.txt");
  ASSERT_EQ(manifest.imports().size(), 1U);
  const auto& import = manifest.imports().front();
  EXPECT_EQ(import.prefix, Path("caf\u00e9"));
  EXPECT_EQ(import.path, Path("@/\U0001f30d.makebelieve"));
  EXPECT_EQ(import.directory, Path("sources/\u6771"));
}

TEST(ManifestUnicode, CarriesNativePathsThroughPatternInstantiation) {
  const auto manifest = makebelieve::Manifest::parse(
      "@/caf\xc3\xa9/$name.o = run cc -c \xe6\x9d\xb1/*{name}.cpp -o %out\n");
  ASSERT_TRUE(manifest.errors().empty()) << manifest.errors()[0].message;
  ASSERT_EQ(manifest.rules().size(), 1U);
  const auto& rule = manifest.rules().front();
  ASSERT_TRUE(rule.is_pattern());
  EXPECT_EQ(rule.pattern->directory, Path("\u6771"));
  const auto matched = makebelieve::Manifest::instantiate(
      rule, "\xe6\x9d\xb1/\xf0\x9f\x8c\x8d.cpp");
  if (!matched.has_value()) {
    FAIL() << "Expected the Unicode source to match the pattern";
  }
  EXPECT_EQ(matched->output, Path("caf\u00e9/\U0001f30d.o"));
  EXPECT_EQ(matched->command,
            "cc -c \xe6\x9d\xb1/\xf0\x9f\x8c\x8d.cpp -o %out");
}

// One parsing case: a manifest, the rules it should yield, the lines it should
// reject, and an identifier that names the case in the test output.
struct ParseCase {
  std::string_view name;
  std::string_view input;
  std::vector<ExpectedRule> expected;
  std::vector<std::size_t> error_lines = {};
};

class ManifestParse : public ::testing::TestWithParam<ParseCase> {};

TEST_P(ManifestParse, YieldsExpectedRules) {
  const ParseCase& c = GetParam();
  const makebelieve::Manifest manifest = makebelieve::Manifest::parse(c.input);

  ASSERT_EQ(manifest.rules().size(), c.expected.size());
  for (std::size_t i = 0; i < c.expected.size(); ++i) {
    EXPECT_EQ(std::format("{}", manifest.rules()[i].output),
              c.expected[i].output);
    EXPECT_EQ(manifest.rules()[i].action, c.expected[i].action);
    EXPECT_EQ(manifest.rules()[i].command, c.expected[i].command);
    const makebelieve::Manifest::Pattern* pattern =
        manifest.rules()[i].pattern.get();
    EXPECT_EQ(pattern != nullptr ? pattern->source : std::string(),
              c.expected[i].source);
    EXPECT_EQ(pattern != nullptr && pattern->over_outputs,
              c.expected[i].over_outputs);
  }

  std::vector<std::size_t> error_lines;
  for (const makebelieve::Manifest::Error& error : manifest.errors()) {
    error_lines.push_back(error.line);
    EXPECT_FALSE(error.message.empty());
  }
  EXPECT_EQ(error_lines, c.error_lines);
}

INSTANTIATE_TEST_SUITE_P(
    Manifest,
    ManifestParse,
    ::testing::Values(
        ParseCase{.name = "empty_text", .input = "", .expected = {}},
        ParseCase{
            .name = "single_run_rule",
            .input = "@/output.txt = run cp input.txt %out\n",
            .expected = {{"output.txt", Action::Run, "cp input.txt %out"}}},
        // `capture` takes the same kind of command, but the bytes it writes to
        // standard output are the ones that count.
        ParseCase{
            .name = "single_capture_rule",
            .input = "@/output.txt = capture echo \"foo\"\n",
            .expected = {{"output.txt", Action::Capture, "echo \"foo\""}}},
        // `copy` names a file instead of a command; the rule keeps it, made
        // relative and normalised, in the same field.
        ParseCase{.name = "single_copy_rule",
                  .input = "@/output.txt = copy src/input.txt\n",
                  .expected = {{"output.txt", Action::Copy, "src/input.txt"}}},
        ParseCase{.name = "normalises_a_copy_source",
                  .input = "@/output.txt = copy ./src/../input.txt\n",
                  .expected = {{"output.txt", Action::Copy, "input.txt"}}},
        // A copy source has to name a file inside the manifest's directory,
        // so every copy has a source the build can watch.
        ParseCase{.name = "rejects_a_copy_source_outside_the_directory",
                  .input = "@/a.txt = copy ../outside.txt\n"
                           "@/b.txt = copy /etc/hosts\n"
                           "@/c.txt = copy subdir/\n"
                           "@/d.txt = copy .\n"
                           "@/e.txt = copy kept.txt\n",
                  .expected = {{"e.txt", Action::Copy, "kept.txt"}},
                  .error_lines = {1, 2, 3, 4}},
        // A copy source under `@/` is another output, which may be declared
        // before or after the copy; it is kept normalised with its `@/`, and
        // `@/` in a command is left for the runner.
        ParseCase{.name = "copies_another_output",
                  .input = "@/a.txt = copy @/./out/../b.txt\n"
                           "@/b.txt = capture cat @/c.txt\n"
                           "@/c.txt = run build %out\n"
                           "@/d.txt = copy @/a.txt\n",
                  .expected = {{"a.txt", Action::Copy, "@/b.txt"},
                               {"b.txt", Action::Capture, "cat @/c.txt"},
                               {"c.txt", Action::Run, "build %out"},
                               {"d.txt", Action::Copy, "@/a.txt"}}},
        // It must name a file inside `@/` that the manifest declares, and not
        // the copy's own output; each error lands in line order with the rest.
        ParseCase{.name = "rejects_a_copy_of_an_undeclared_output",
                  .input = "@/a.txt = copy @/missing.txt\n"
                           "@/b.txt = copy @/../escape.txt\n"
                           "@/c.txt = copy @/c.txt\n"
                           "@/d.txt = copy @/dir\n"
                           "not a rule\n"
                           "@/dir/e.txt = run e\n"
                           "@/f.txt = copy @/dir/e.txt\n",
                  .expected = {{"dir/e.txt", Action::Run, "e"},
                               {"f.txt", Action::Copy, "@/dir/e.txt"}},
                  .error_lines = {1, 2, 3, 4, 5}},
        // `tracing` takes nothing after it: the output is makebelieve's own
        // trace.
        ParseCase{.name = "single_tracing_rule",
                  .input = "@/trace.json = tracing  \n",
                  .expected = {{"trace.json", Action::Tracing, ""}}},
        ParseCase{.name = "rejects_a_tracing_rule_with_an_argument",
                  .input = "@/a.json = tracing everything\n"
                           "@/b.json = tracing\n",
                  .expected = {{"b.json", Action::Tracing, ""}},
                  .error_lines = {1}},
        // Nor does `status`: the output is what is building and failing.
        ParseCase{.name = "single_status_rule",
                  .input = "@/status.txt = status\n",
                  .expected = {{"status.txt", Action::Status, ""}}},
        ParseCase{.name = "rejects_a_status_rule_with_an_argument",
                  .input = "@/a.txt = status everything\n"
                           "@/b.txt = status\n",
                  .expected = {{"b.txt", Action::Status, ""}},
                  .error_lines = {1}},
        // A copy source is a path, not a command line, so the whole of the
        // rest of the line is the path - spaces and all.
        ParseCase{.name = "keeps_spaces_in_a_copy_source",
                  .input = "@/output.txt = copy my input.txt\n",
                  .expected = {{"output.txt", Action::Copy, "my input.txt"}}},
        // The `@/` prefix is stripped and surrounding whitespace trimmed from
        // the output, the action and the command - but not from the start of
        // the line, where it would make the line a variable.
        ParseCase{.name = "strips_prefix_and_trims_whitespace",
                  .input = "@/out/foo.o   =   run   build foo   \n",
                  .expected = {{"out/foo.o", Action::Run, "build foo"}}},
        ParseCase{.name = "keeps_declaration_order",
                  .input = "@/one.txt = run a\n"
                           "@/two.txt = capture b\n"
                           "@/three.txt = copy c\n"
                           "@/four.txt = run d\n",
                  .expected = {{"one.txt", Action::Run, "a"},
                               {"two.txt", Action::Capture, "b"},
                               {"three.txt", Action::Copy, "c"},
                               {"four.txt", Action::Run, "d"}}},
        ParseCase{
            .name = "skips_comments_and_blank_lines",
            .input = "# a comment\n"
                     "\n"
                     "   \n"
                     "@/output.txt = run cp input.txt %out\n"
                     "# trailing comment\n",
            .expected = {{"output.txt", Action::Run, "cp input.txt %out"}}},
        // A path without the `@/` prefix is outside the output namespace, and
        // a line with no `=` is not a rule at all; both are rejected.
        ParseCase{.name = "rejects_lines_outside_the_output_namespace",
                  .input = "plain.txt = run cp input.txt %out\n"
                           "just some words\n"
                           "@/kept.txt = run cp input.txt %out\n",
                  .expected = {{"kept.txt", Action::Run, "cp input.txt %out"}},
                  .error_lines = {1, 2}},
        ParseCase{.name = "rejects_empty_output_or_command",
                  .input = "@/ = run cp input.txt %out\n"
                           "@/output.txt = run\n"
                           "@/output.txt = capture\n"
                           "@/output.txt = copy\n"
                           "@/output.txt =\n",
                  .expected = {},
                  .error_lines = {1, 2, 3, 4, 5}},
        // Only `run`, `capture`, `copy`, `tracing` and `status` name an
        // action; anything else - a bare command, a word that merely starts
        // with one of them, or a rule invocation - is rejected rather than
        // guessed at.
        ParseCase{.name = "rejects_an_unknown_action",
                  .input = "@/output.txt = cp input.txt %out\n"
                           "@/output.txt = running cp input.txt %out\n"
                           "@/output.txt = copying input.txt\n"
                           "@/output.txt = tracingfile\n"
                           "@/output.txt = statusfile\n"
                           "@/foo.o = !cc foo.cpp\n",
                  .expected = {},
                  .error_lines = {1, 2, 3, 4, 5, 6}},
        // Syntax the manifest format documents but the parser does not handle
        // yet is rejected rather than misread.
        ParseCase{.name = "rejects_unsupported_syntax",
                  .input = "flags = -O2\n"
                           "rule cc = clang++ -c %in -o %out\n",
                  .expected = {},
                  .error_lines = {1, 2}},
        ParseCase{.name = "rejects_outputs_outside_the_output_directory",
                  .input = "@/../escape.txt = run a\n"
                           "@/dir/ = run b\n"
                           "@/. = run c\n"
                           "@/a/.. = run d\n",
                  .expected = {},
                  .error_lines = {1, 2, 3, 4}},
        ParseCase{.name = "normalises_outputs",
                  .input = "@/a/./b/../c.txt = run a\n",
                  .expected = {{"a/c.txt", Action::Run, "a"}}},
        ParseCase{.name = "rejects_an_output_declared_twice",
                  .input = "@/output.txt = run a\n"
                           "@/output.txt = run b\n",
                  .expected = {{"output.txt", Action::Run, "a"}},
                  .error_lines = {2}},
        // One path cannot be both a file and a directory, in either order.
        ParseCase{.name = "rejects_an_output_inside_another",
                  .input = "@/out = run a\n"
                           "@/out/file.txt = run b\n",
                  .expected = {{"out", Action::Run, "a"}},
                  .error_lines = {2}},
        ParseCase{.name = "rejects_an_output_that_is_a_directory_of_another",
                  .input = "@/out/deep/file.txt = run a\n"
                           "@/out/deep = run b\n"
                           "@/out/other.txt = run c\n",
                  .expected = {{"out/deep/file.txt", Action::Run, "a"},
                               {"out/other.txt", Action::Run, "c"}},
                  .error_lines = {2}},
        // A capture in the command makes a pattern rule, whose sources are
        // those of the first word to hold a capture, normalised; the command
        // is kept verbatim, but for what each capture matched, and a `*` that
        // is not a capture is the shell's.
        ParseCase{
            .name = "pattern_run_rule",
            .input = "@/out/$name.o = run cc -c ./src/*{name}.cpp -o %out *\n",
            .expected = {{"out/${name}.o", Action::Run,
                          "cc -c ./src/${name}.cpp -o %out *",
                          "src/*{name}.cpp"}}},
        // A pattern copy's whole path is its pattern.
        ParseCase{
            .name = "pattern_copy_rule",
            .input = "@/$n.txt = copy my notes/note-*{n}.md\n",
            .expected = {{"${n}.txt", Action::Copy, "my notes/note-${n}.md",
                          "my notes/note-*{n}.md"}}},
        // `**` captures, expressions with balanced braces, and `${name}`.
        ParseCase{.name = "pattern_with_every_kind_of_capture",
                  .input = "@/$y/${dir}_x/$n.html = run pandoc "
                           "content/**{dir}/*{y:\\d{4}}-*{n}.md -o %out\n",
                  .expected = {{"${y}/${dir}_x/${n}.html", Action::Run,
                                "pandoc content/${dir}/${y}-${n}.md -o %out",
                                "content/**{dir}/*{y:\\d{4}}-*{n}.md"}}},
        // Without a capture, a `*` in a command is the shell's, as is one
        // not followed by `{`, a name and `}` or `:`.
        ParseCase{
            .name = "a_star_that_is_not_a_capture_is_the_shells",
            .input = "@/all.txt = capture cat src/*.txt\n"
                     "@/b.txt = run cp *{.c,.h} *{a,b} ** dir\n",
            .expected = {{"all.txt", Action::Capture, "cat src/*.txt"},
                         {"b.txt", Action::Run, "cp *{.c,.h} *{a,b} ** dir"}}},
        // The bare `*` wildcard is gone: a `*` in an output path is an
        // error, whatever the command holds.
        ParseCase{.name = "rejects_a_star_in_an_output_path",
                  .input = "@/out/*.o = run cc -c src/*.cpp -o %out\n"
                           "@/out/*{x}.o = run cc -c src/*{x}.cpp\n"
                           "@/*.json = tracing\n",
                  .expected = {},
                  .error_lines = {1, 2, 3}},
        // The source pattern must be an unquoted path inside the manifest's
        // directory, or inside `@/`, keep its captures once normalised, and
        // hold valid expressions.
        ParseCase{.name = "rejects_a_malformed_source_pattern",
                  .input = "@/$x.o = run cc ../*{x}.cpp\n"
                           "@/$x.o = run cc \"src/*{x}.cpp\"\n"
                           "@/$x.o = run cc @/../gen/*{x}.cpp\n"
                           "@/$x.o = run cc src/*{x}/../a.cpp\n"
                           "@/$x.o = copy src/*{x}/\n"
                           "@/$x.o = run cc src/*{x:[}.cpp\n"
                           "@/$x.o = run cc src/*{x:\\d{4}.cpp\n",
                  .expected = {},
                  .error_lines = {1, 2, 3, 4, 5, 6, 7}},
        // Captures go only in the source pattern, each name once, used in
        // the output's path, and not set as well.
        ParseCase{
            .name = "rejects_misplaced_or_unused_captures",
            .input = "@/$x.o = run cc src/*{x}.cpp -o out/*{y}\n"  // 1
                     "@/$x.o = run cc src/*{x}-*{x}.cpp\n"         // 2
                     "@/a.o = run cc src/*{x}.cpp\n"               // 3
                     "@/$x.o = run cc src/*{x}.cpp\n"              // 4
                     "    x = 1\n"
                     "@/$x/$y.o = run cc src/$x/*{y}.cpp\n"  // 6: `$x` unset
                     "@/$y.o = run cc src/*{y}.cpp $x\n"
                     "@/$z.o = run cc src/*{y}.cpp\n",  // 8
            .expected = {{"${y}.o", Action::Run, "cc src/${y}.cpp $x",
                          "src/*{y}.cpp"}},
            .error_lines = {1, 2, 3, 4, 6, 8}},
        // Every `$name` in a path must be captured or set, rule or none, and
        // an output that uses no rule may set variables for its own line.
        ParseCase{.name = "rejects_an_unset_variable_in_a_path",
                  .input = "@/$x.o = run cc src/main.cpp\n"
                           "@/${HOME}/a = run a\n"
                           "@/$lang/index.html = run pandoc -M lang=$lang -o "
                           "%out\n"
                           "    lang = en\n",
                  .expected = {{"en/index.html", Action::Run,
                                "pandoc -M lang=en -o %out"}},
                  .error_lines = {1, 2}},
        // Rules that could produce the same path, depending on the source
        // files there are, are accepted: only the paths they both come to
        // produce fail, which is the build's concern, not the manifest's.
        ParseCase{.name = "accepts_outputs_a_pattern_could_also_produce",
                  .input = "@/out/$n.foo = copy src/*{n}.txt\n"
                           "@/out/a.foo = run a\n"
                           "@/out/lib$n.foo = copy src/*{n}.txt\n"
                           "@/out/x.foo/y = run b\n",
                  .expected = {{"out/${n}.foo", Action::Copy, "src/${n}.txt",
                                "src/*{n}.txt"},
                               {"out/a.foo", Action::Run, "a"},
                               {"out/lib${n}.foo", Action::Copy, "src/${n}.txt",
                                "src/*{n}.txt"},
                               {"out/x.foo/y", Action::Run, "b"}}},
        // Even two patterns with the same output.
        ParseCase{
            .name = "accepts_patterns_sharing_an_output",
            .input = "@/src/$n.js = copy src/*{n}.js\n"
                     "@/src/$n.js = run esbuild src/*{n}.ts --outfile=%out\n",
            .expected =
                {{"src/${n}.js", Action::Copy, "src/${n}.js", "src/*{n}.js"},
                 {"src/${n}.js", Action::Run,
                  "esbuild src/${n}.ts --outfile=%out", "src/*{n}.ts"}}},
        // But a pattern still cannot need a directory where a simple rule
        // declares a file.
        ParseCase{.name = "rejects_a_pattern_inside_a_declared_output",
                  .input = "@/out = run a\n"
                           "@/out/$n.o = copy src/*{n}.c\n",
                  .expected = {{"out", Action::Run, "a"}},
                  .error_lines = {2}},
        // A source pattern under `@/` matches outputs instead of source
        // files, whatever declares them, and is kept without its `@/`.
        ParseCase{
            .name = "pattern_over_outputs",
            .input = "@/gen/$n.md = capture render src/*{n}.txt\n"
                     "@/html/$n.html = run pandoc @/./gen/*{n}.md -o %out\n"
                     "@/site/$n.md = copy @/gen/*{n}.md\n",
            .expected = {{"gen/${n}.md", Action::Capture, "render src/${n}.txt",
                          "src/*{n}.txt"},
                         {"html/${n}.html", Action::Run,
                          "pandoc @/./gen/${n}.md -o %out", "gen/*{n}.md",
                          true},
                         {"site/${n}.md", Action::Copy, "@/gen/${n}.md",
                          "gen/*{n}.md", true}}},
        // A pattern that could match what it produces - itself, or through
        // others - would declare outputs without end.
        ParseCase{.name = "rejects_patterns_that_feed_themselves",
                  .input = "@/gen/$n.md.md = copy @/gen/*{n}.md\n"
                           "@/a/$n.x = copy @/b/*{n}.y\n"
                           "@/b/lib$n.y = copy @/c/*{n}.z\n"
                           "@/c/$n.z = copy @/a/*{n}.x\n"
                           "@/d/$n.x = copy @/a/*{n}.x\n"
                           "@/e/$n.md = copy @/e/sub/*{n}.md\n"
                           "@/f/$n.html = copy @/f/*{n}.md\n"
                           "@/g/x/$n.md = copy @/g/**{n}.md\n"
                           "@/h/$n.txt = copy @/h/**{n}.md\n",
                  .expected = {{"d/${n}.x", Action::Copy, "@/a/${n}.x",
                                "a/*{n}.x", true},
                               {"e/${n}.md", Action::Copy, "@/e/sub/${n}.md",
                                "e/sub/*{n}.md", true},
                               {"f/${n}.html", Action::Copy, "@/f/${n}.md",
                                "f/*{n}.md", true},
                               {"h/${n}.txt", Action::Copy,
                                "@/h/${n}.md", "h/**{n}.md", true}},
                  .error_lines = {1, 2, 3, 4, 8}},
        // An output assigned a `!rule` declared above it takes the rule's
        // action and its body, with `%in` replaced by the rest of the line
        // and each variable by the value set under the output or, failing
        // that, under the rule.
        ParseCase{.name = "uses_a_rule",
                  .input = "!cc = run clang++ $flags -c %in -o %out\n"
                           "    flags = -O2\n"
                           "@/foo.o = !cc foo.cpp\n"
                           "@/bar.o = !cc bar.cpp\n"
                           "    flags = -O0 -g\n",
                  .expected = {{"foo.o", Action::Run,
                                "clang++ -O2 -c foo.cpp -o %out"},
                               {"bar.o", Action::Run,
                                "clang++ -O0 -g -c bar.cpp -o %out"}}},
        // A rule may be a `capture` or a `copy` too, need not take a `%in`,
        // and may leave a variable for each use to set. A copy's path is
        // checked and normalised once it is whole.
        ParseCase{.name = "uses_capture_and_copy_rules",
                  .input = "!describe = capture git describe $what\n"
                           "@/version.txt = !describe\n"
                           "  what = --tags\n"
                           "!publish = copy ./pub/%in\n"
                           "@/a.txt = !publish a.txt\n"
                           "@/b.txt = !publish ../../b.txt\n",
                  .expected = {{"version.txt", Action::Capture,
                                "git describe --tags"},
                               {"a.txt", Action::Copy, "pub/a.txt"}},
                  .error_lines = {6}},
        // The rule is expanded before the output is looked at, so a pattern
        // finds its sources in what `%in` became, and a capture gives a
        // variable of the rule with no default its value - or overrides one.
        ParseCase{.name = "uses_a_rule_for_a_pattern",
                  .input = "!cc = run cc $flags -c %in -o $name.o\n"
                           "@/out/$name.o = !cc src/*{name}.cpp\n"
                           "    flags = -O2\n"
                           "!pandoc = run pandoc %in -M lang=$lang\n"
                           "    lang = en\n"
                           "@/$lang/$n.html = !pandoc posts/*{n}.*{lang}.md\n",
                  .expected = {{"out/${name}.o", Action::Run,
                                "cc -O2 -c src/${name}.cpp -o ${name}.o",
                                "src/*{name}.cpp"},
                               {"${lang}/${n}.html", Action::Run,
                                "pandoc posts/${n}.${lang}.md -M lang=${lang}",
                                "posts/*{n}.*{lang}.md"}}},
        // A capture may come from the rule's own body.
        ParseCase{.name = "takes_a_capture_from_a_rules_body",
                  .input = "!page = run pandoc content/**{path}.md -o %out\n"
                           "@/$path.html = !page\n",
                  .expected = {{"${path}.html", Action::Run,
                                "pandoc content/${path}.md -o %out",
                                "content/**{path}.md"}}},
        // A rule's default is for its body: naming it on an output's line is
        // an error unless the output sets it.
        ParseCase{.name = "rejects_naming_a_rules_default_on_its_line",
                  .input = "!cc = run cc $flags %in\n"
                           "    flags = -O2\n"
                           "@/a.o = !cc a.cpp $flags\n"
                           "@/b.o = !cc b.cpp $flags\n"
                           "    flags = -g\n",
                  .expected = {{"b.o", Action::Run, "cc -g b.cpp -g"}},
                  .error_lines = {3}},
        // `$$` is a `$` for the shell, so `$${z}` is the shell's `${z}`, as
        // is a `$` before anything that cannot start a name. A variable may be
        // set to nothing, and its name ends where the next `$` begins.
        ParseCase{.name = "leaves_other_dollars_for_the_shell",
                  .input = "!r = run echo $$HOME $(date) $1 $x$y $${z} 100$\n"
                           "\tx = a\n"
                           "\ty =\n"
                           "@/o.txt = !r\n",
                  .expected = {{"o.txt", Action::Run,
                                "echo $HOME $(date) $1 a ${z} 100$"}}},
        // What a variable or `%in` is replaced with is not expanded again.
        ParseCase{.name = "does_not_expand_what_it_substitutes",
                  .input = "!r = run tool $a %in\n"
                           "  a = $b %in\n"
                           "@/o.txt = !r $c.txt\n",
                  .expected = {{"o.txt", Action::Run, "tool $b %in $c.txt"}}},
        // Any run of spaces and tabs indents a line, however long or mixed.
        ParseCase{.name = "takes_any_indentation",
                  .input = "!r = run tool $a $b $c $d\n"
                           " a = 1\n"
                           "\tb = 2\n"
                           "\t\t  c = 3\n"
                           "        d = 4\n"
                           "@/o.txt = !r\n",
                  .expected = {{"o.txt", Action::Run, "tool 1 2 3 4"}}},
        // Blank lines and comments do not end the lines under a rule.
        ParseCase{.name = "skips_blanks_and_comments_among_variables",
                  .input = "!r = run tool $a $b\n"
                           "\n"
                           "  # the first\n"
                           "  a = 1\n"
                           "# the second\n"
                           "  b = 2\n"
                           "@/o.txt = !r\n",
                  .expected = {{"o.txt", Action::Run, "tool 1 2"}}},
        // An output that sets and captures nothing expands nothing on its
        // own line: `$`, `$$` and `%in` in its command are the shell's.
        ParseCase{
            .name = "expands_nothing_on_a_line_that_sets_nothing",
            .input = "!r = run tool $a\n"
                     "  a = 1\n"
                     "@/o.txt = run echo $a $$a %in > %out\n",
            .expected = {{"o.txt", Action::Run, "echo $a $$a %in > %out"}}},
        // One that sets or captures something expands only those names, and
        // `$$`, leaving the rest to the shell.
        ParseCase{.name = "expands_only_what_a_line_sets_or_captures",
                  .input = "@/$x.txt = run echo $$HOME $HOME ${x}_draft $y "
                           "src/*{x}.md\n"
                           "@/o.txt = run echo $$a $b ${a}_c\n"
                           "    a = 1\n",
                  .expected = {{"${x}.txt", Action::Run,
                                "echo $HOME $HOME ${x}_draft $y src/${x}.md",
                                "src/*{x}.md"},
                               {"o.txt", Action::Run, "echo $a $b 1_c"}}},
        ParseCase{
            .name = "rejects_misused_rules",
            .input = "@/a = !cc a.cpp\n"  // 1: declared only below
                     "!cc = run cc $flags %in\n"
                     "!cc = run again\n"  // 3: declared twice
                     "!9x = run a\n"      // 4: not a name
                     "!t = tracing\n"     // 5: not an action for a rule
                     "!e = run\n"         // 6: no command
                     "@/b = !cc\n"        // 7: nothing for `%in`
                     "@/c = !cc c.cpp\n"  // 8: `flags` never set
                     "@/d = !cc d.cpp\n"
                     "  flags = -O2\n"
                     "  other = 1\n"  // 11: not one of its variables
                     "@/e = !cc e.cpp\n"
                     "  flags = 1\n"
                     "  flags = 2\n"  // 14: set twice
                     "  nonsense\n"   // 15: not `name = value`
                     "@/f = run f\n"
                     "  flags = 1\n"  // 17: not used on its line
                     "!n = capture date\n"
                     "@/g = !n arg\n"  // 19: no `%in` to take it
                     "!u = run $a\n"
                     "  b = 1\n"   // 21: a default it never uses
                     "@/h = !u\n"  // 22: so `!u` was not declared
                     "@/i = !cc i.cpp\n"
                     "  flags = -O1\n",
            .expected = {{"i", Action::Run, "cc -O1 i.cpp"}},
            .error_lines = {1, 3, 4, 5, 6, 7, 8, 11, 14, 15, 17, 19, 21, 22}},
        // An indented line belongs to the line above it, so one with nothing
        // above it belongs nowhere.
        ParseCase{.name = "rejects_an_indented_first_line",
                  .input = "  @/a.txt = run a\n"
                           "@/b.txt = run b\n",
                  .expected = {{"b.txt", Action::Run, "b"}},
                  .error_lines = {1}},
        ParseCase{
            .name = "handles_a_final_line_without_a_newline",
            .input = "@/output.txt = run cp input.txt %out",
            .expected = {{"output.txt", Action::Run, "cp input.txt %out"}}}),
    [](const ::testing::TestParamInfo<ParseCase>& info) {
      return std::string(info.param.name);
    });

// Each mistake with captures and variables is explained, so whoever wrote
// it can tell what to do instead.
TEST(ManifestParse, ExplainsEachMistake) {
  const std::vector<std::pair<std::string_view, std::string_view>> cases = {
      {"@/out/*.o = run cc -c src/*.cpp -o %out\n",
       "capture part of its source pattern with `*{name}` and use it in the "
       "path as `$name`"},
      {"@/$x.o = run cc src/*{x}.cpp -o *{y}\n", "outside its source pattern"},
      {"@/$x.o = run cc src/*{x}-*{x}.cpp\n", "captures `$x` twice"},
      {"@/a.o = run cc src/*{x}.cpp\n", "captures `$x` but never uses it"},
      {"@/$x.o = run cc src/*{x}.cpp\n    x = 1\n",
       "both captures and sets `$x`"},
      {"@/$x.o = run cc src/main.cpp\n", "neither captures nor sets"},
      {"!cc = run cc $flags %in\n    flags = -O2\n@/a.o = !cc a.cpp $flags\n",
       "for the rule's body alone"},
      {"!cc = run cc $flags %in\n@/a.o = !cc a.cpp\n", "has no default"},
      {"@/o.txt = run echo\n    x = 1\n", "which its line never uses"},
      {"@/$x.o = run cc \"src/*{x}.cpp\"\n", "must be an unquoted path"},
      {"@/$x.o = run cc src/*{x:[}.cpp\n", "not a valid ECMAScript"},
      {"@/$x.o = run cc src/*{x:\\d{4}.cpp\n", "has no `}` to end it"},
      {"@/$y.o = copy src/$y/*{y}.c\n",
       "uses a variable it captures in its source pattern"},
      {"@/gen/$n.md.md = copy @/gen/*{n}.md\n", "would never end"},
  };
  for (const auto& [input, message] : cases) {
    const makebelieve::Manifest manifest = makebelieve::Manifest::parse(input);
    ASSERT_EQ(manifest.errors().size(), 1U) << input;
    EXPECT_TRUE(manifest.errors()[0].message.contains(message))
        << input << manifest.errors()[0].message;
    EXPECT_TRUE(manifest.rules().empty()) << input;
  }
}

// The rule @a manifest's only rule stands for given @a path, or nullopt.
std::optional<makebelieve::Manifest::Rule> instantiate(
    std::string_view manifest,
    std::string_view path) {
  const makebelieve::Manifest parsed = makebelieve::Manifest::parse(manifest);
  EXPECT_TRUE(parsed.errors().empty()) << manifest;
  EXPECT_EQ(parsed.rules().size(), 1U) << manifest;
  if (parsed.rules().size() != 1U) {
    return std::nullopt;
  }
  EXPECT_TRUE(parsed.rules()[0].is_pattern());
  return makebelieve::Manifest::instantiate(parsed.rules()[0], path);
}

using Made = std::pair<std::string, std::string>;

// The output and command @a manifest's only rule makes of @a path, or empty
// strings if it does not match.
Made made(std::string_view manifest, std::string_view path) {
  const auto rule = instantiate(manifest, path);
  if (!rule.has_value()) {
    return {};
  }
  EXPECT_FALSE(rule->is_pattern());
  return {std::format("{}", rule->output), rule->command};
}

// A pattern rule stands for one simple rule per matching path, with what each
// capture matched put into the output and the command.
TEST(ManifestInstantiate, SubstitutesEachCapture) {
  const makebelieve::Manifest manifest = makebelieve::Manifest::parse(
      "# objects\n"
      "@/out/lib$name.o = run cc -c src/*{name}.cpp -MF $name.d -o %out\n");
  ASSERT_EQ(manifest.rules().size(), 1U);
  const makebelieve::Manifest::Rule& rule = manifest.rules()[0];
  ASSERT_TRUE(rule.is_pattern());
  EXPECT_EQ(rule.line, 2U);
  EXPECT_EQ(rule.text,
            "@/out/lib$name.o = run cc -c src/*{name}.cpp -MF $name.d -o "
            "%out");
  EXPECT_EQ(rule.pattern->directory, Path("src"));
  EXPECT_FALSE(rule.pattern->recursive);

  const auto matched = makebelieve::Manifest::instantiate(rule, "src/main.cpp");
  ASSERT_TRUE(matched.has_value());
  EXPECT_EQ(matched->output, Path("out") / "libmain.o");
  EXPECT_EQ(matched->action, Action::Run);
  EXPECT_EQ(matched->command, "cc -c src/main.cpp -MF main.d -o %out");
  EXPECT_FALSE(matched->is_pattern());
  // It keeps the line, and the text, of the rule it stands for.
  EXPECT_EQ(matched->line, 2U);
  EXPECT_EQ(matched->text, rule.text);

  // A capture matches at least one character, never a `/`, and the whole
  // path must match.
  for (const std::string_view path :
       {"src/.cpp", "src/main.c", "src/main.cpp.bak", "src/a/b.cpp", "main.cpp",
        "x/src/main.cpp"}) {
    EXPECT_FALSE(makebelieve::Manifest::instantiate(rule, path).has_value())
        << path;
  }
}

// Captures can lay a path out differently, each taking as little as it can
// from the left.
TEST(ManifestInstantiate, LaysOutADatedPost) {
  constexpr std::string_view manifest =
      "@/$year/$month/$day/$name.html = run pandoc "
      "posts/*{year}-*{month}-*{day}-*{name}.md -o %out\n";
  EXPECT_EQ(made(manifest, "posts/2024-01-02-my-post.md"),
            (Made{"2024/01/02/my-post.html",
                  "pandoc posts/2024-01-02-my-post.md -o %out"}));
  EXPECT_EQ(made(manifest, "posts/about-us-page-v2.md"),
            (Made{"about/us/page/v2.html",
                  "pandoc posts/about-us-page-v2.md -o %out"}));
  EXPECT_EQ(made(manifest, "posts/about-us.md"), Made{});
}

// An expression captures only what it matches in full; a path no split
// matches is skipped.
TEST(ManifestInstantiate, HoldsCapturesToTheirExpressions) {
  constexpr std::string_view manifest =
      "@/$year/$month/$day/$name.html = run pandoc "
      "posts/*{year:\\d{4}}-*{month:\\d\\d}-*{day:\\d\\d}-*{name}.md -o "
      "%out\n";
  EXPECT_EQ(made(manifest, "posts/2024-01-02-my-post.md"),
            (Made{"2024/01/02/my-post.html",
                  "pandoc posts/2024-01-02-my-post.md -o %out"}));
  EXPECT_EQ(made(manifest, "posts/about-us-page-v2.md"), Made{});
  EXPECT_EQ(made(manifest, "posts/24-01-02-x.md"), Made{});
}

// `**` reaches into subdirectories, and `*` never holds a `/`, so a path can
// be taken apart into its directory and its file name.
TEST(ManifestInstantiate, TakesADirectoryAndAFileName) {
  constexpr std::string_view split =
      "@/$dir/index/$name.html = copy content/**{dir}/*{name}.md\n";
  EXPECT_EQ(made(split, "content/a/b/c.md"),
            (Made{"a/b/index/c.html", "content/a/b/c.md"}));
  EXPECT_EQ(made(split, "content/a/c.md"),
            (Made{"a/index/c.html", "content/a/c.md"}));
  EXPECT_EQ(made(split, "content/c.md"), Made{});

  constexpr std::string_view whole =
      "@/$path.html = run pandoc content/**{path}.md -o %out\n";
  EXPECT_EQ(made(whole, "content/blog/2024/intro.md"),
            (Made{"blog/2024/intro.html",
                  "pandoc content/blog/2024/intro.md -o %out"}));

  for (const std::string_view manifest : {split, whole}) {
    const makebelieve::Manifest parsed = makebelieve::Manifest::parse(manifest);
    ASSERT_EQ(parsed.rules().size(), 1U);
    EXPECT_EQ(parsed.rules()[0].pattern->directory, Path("content"));
    EXPECT_TRUE(parsed.rules()[0].pattern->recursive);
  }
}

// An expression's own quantifiers decide how much it takes, but a `*{}` never
// holds a `/` whatever its expression allows, and a back reference counts
// within its own expression.
TEST(ManifestInstantiate, LetsAnExpressionDecideHowMuchItTakes) {
  EXPECT_EQ(made("@/$a/$b = copy src/**{a:.+}-**{b}\n", "src/x-y-z"),
            (Made{"x-y/z", "src/x-y-z"}));
  EXPECT_EQ(made("@/$a/$b = copy src/**{a}-**{b}\n", "src/x-y-z"),
            (Made{"x/y-z", "src/x-y-z"}));
  EXPECT_EQ(made("@/$x.txt = copy src/*{x:.+}.md\n", "src/a/b.md"), Made{});
  EXPECT_EQ(made("@/$x.txt = copy src/*{x:[\\s\\S]+}.md\n", "src/a/b.md"),
            Made{});
  EXPECT_EQ(made("@/$x.txt = copy src/*{x:.+}.md\n", "src/a.b.md"),
            (Made{"a.b.txt", "src/a.b.md"}));
  constexpr std::string_view repeated =
      "@/$d/$x.txt = copy src/*{d:(\\w)\\1}-*{x:(\\w)\\1}.txt\n";
  EXPECT_EQ(made(repeated, "src/aa-bb.txt"),
            (Made{"aa/bb.txt", "src/aa-bb.txt"}));
  EXPECT_EQ(made(repeated, "src/aa-bc.txt"), Made{});
  EXPECT_EQ(made(repeated, "src/ab-bb.txt"), Made{});
}

// Captures go into a rule's body, and literal text in the pattern matches
// only itself.
TEST(ManifestInstantiate, FillsARulesBody) {
  constexpr std::string_view manifest =
      "!post = run pandoc -M date=$year-$month-$day %in -o %out\n"
      "@/$year/$month/$day/$name.html = !post "
      "posts/*{year}-*{month}-*{day}-*{name}.md\n";
  EXPECT_EQ(made(manifest, "posts/2024-01-02-my-post.md"),
            (Made{"2024/01/02/my-post.html",
                  "pandoc -M date=2024-01-02 posts/2024-01-02-my-post.md -o "
                  "%out"}));
  EXPECT_EQ(made("@/$x = copy a.b(c)/*{x}\n", "a.b(c)/d"),
            (Made{"d", "a.b(c)/d"}));
  EXPECT_EQ(made("@/$x = copy a.b(c)/*{x}\n", "aXb(c)/d"), Made{});
}

// A pattern over outputs matches paths beneath `@/`, and its command keeps
// the `@/` that names the output.
TEST(ManifestInstantiate, MatchesOutputs) {
  EXPECT_EQ(
      made("@/site/$n.html = run pandoc @/gen/*{n}.md -o %out\n", "gen/a.md"),
      (Made{"site/a.html", "pandoc @/gen/a.md -o %out"}));
  EXPECT_EQ(made("@/site/$n.md = copy @/gen/*{n}.md\n", "gen/a.md"),
            (Made{"site/a.md", "@/gen/a.md"}));
}

// A manifest imported under `@/blog/`, working in `posts/`, given `$css`.
makebelieve::Manifest::Context blog_context() {
  return makebelieve::Manifest::Context{.prefix = "blog",
                                        .directory = "posts",
                                        .variables = {{"css", "@/style.css"}},
                                        .rules = nullptr};
}

// Every `@/` an imported manifest writes stands for its prefix, and its
// source paths and commands are relative to its working directory.
TEST(ManifestImported, ResolvesPathsFromItsPrefixAndDirectory) {
  const makebelieve::Manifest manifest = makebelieve::Manifest::parse(
      "@/index.html = run pandoc index.md -o %out\n"
      "@/notes.md = copy notes.md\n"
      "@/latest.html = copy @/index.html\n"
      "@/$name.txt = capture cat *{name}.txt\n",
      blog_context());
  ASSERT_TRUE(manifest.errors().empty()) << manifest.errors()[0].message;
  ASSERT_EQ(manifest.rules().size(), 4U);

  const auto& run = manifest.rules()[0];
  EXPECT_EQ(run.output, Path("blog/index.html"));
  EXPECT_EQ(run.command, "pandoc index.md -o %out");
  EXPECT_EQ(run.directory, Path("posts"));
  EXPECT_EQ(run.text, "@/index.html = run pandoc index.md -o %out");

  const auto& copy = manifest.rules()[1];
  EXPECT_EQ(copy.output, Path("blog/notes.md"));
  EXPECT_EQ(copy.command, "posts/notes.md");
  EXPECT_EQ(copy.directory, Path());

  EXPECT_EQ(manifest.rules()[2].command, "@/blog/index.html");

  const auto& pattern = manifest.rules()[3];
  ASSERT_TRUE(pattern.is_pattern());
  EXPECT_EQ(pattern.pattern->directory, Path("posts"));
  const auto matched =
      makebelieve::Manifest::instantiate(pattern, "posts/hello.txt");
  ASSERT_TRUE(matched.has_value());
  EXPECT_EQ(matched->output, Path("blog/hello.txt"));
  EXPECT_EQ(matched->command, "cat hello.txt");
  EXPECT_EQ(matched->directory, Path("posts"));
}

// A manifest generated at `@/gen/`, imported under `@/blog/`.
makebelieve::Manifest::Context generated_context() {
  return makebelieve::Manifest::Context{.prefix = "blog",
                                        .directory = "@/gen",
                                        .variables = {},
                                        .rules = nullptr};
}

// A generated manifest works in the directory of outputs it is in, so its
// relative paths name outputs there, and its commands run there.
TEST(ManifestImported, WorksInADirectoryOfOutputs) {
  const makebelieve::Manifest manifest = makebelieve::Manifest::parse(
      "@/index.html = run pandoc index.md -o %out\n"
      "@/notes.md = copy notes.md\n"
      "@/$name.txt = capture cat *{name}.txt\n",
      generated_context());
  ASSERT_TRUE(manifest.errors().empty()) << manifest.errors()[0].message;
  ASSERT_EQ(manifest.rules().size(), 3U);
  EXPECT_EQ(manifest.rules()[0].directory, Path("@/gen"));
  EXPECT_EQ(manifest.rules()[1].command, "@/gen/notes.md");

  const auto& pattern = manifest.rules()[2];
  ASSERT_TRUE(pattern.is_pattern());
  EXPECT_TRUE(pattern.pattern->over_outputs);
  EXPECT_EQ(pattern.pattern->directory, Path("gen"));
  const auto matched = makebelieve::Manifest::instantiate(pattern, "gen/a.txt");
  ASSERT_TRUE(matched.has_value());
  EXPECT_EQ(matched->output, Path("blog/a.txt"));
  EXPECT_EQ(matched->command, "cat a.txt");
  EXPECT_EQ(matched->directory, Path("@/gen"));
}

// The variables an import sets expand on the lines of the outputs, and in
// the values they set, but are not a rule's: its body has only what it is
// given.
TEST(ManifestImported, ExpandsWhatItsImportSetsOnOutputLines) {
  const makebelieve::Manifest manifest = makebelieve::Manifest::parse(
      "!page = run pandoc --css $style %in -o %out\n"
      "@/a.html = run pandoc --css $css a.md -o %out $$HOME\n"
      "@/b.html = !page b.md --toc $css\n"
      "    style = $css\n"
      "@/c.html = run cat $other > %out\n",
      blog_context());
  ASSERT_TRUE(manifest.errors().empty()) << manifest.errors()[0].message;
  ASSERT_EQ(manifest.rules().size(), 3U);
  EXPECT_EQ(manifest.rules()[0].command,
            "pandoc --css @/style.css a.md -o %out $HOME");
  EXPECT_EQ(manifest.rules()[1].command,
            "pandoc --css @/style.css b.md --toc @/style.css -o %out");
  // Anything else is the shell's.
  EXPECT_EQ(manifest.rules()[2].command, "cat $other > %out");
  EXPECT_EQ(manifest.used_variables(),
            (std::set<std::string, std::less<>>{"css"}));

  // A rule's body sees nothing it is not given.
  const makebelieve::Manifest unset = makebelieve::Manifest::parse(
      "!page = run pandoc --css $css %in -o %out\n"
      "@/a.html = !page a.md\n",
      blog_context());
  ASSERT_EQ(unset.errors().size(), 1U);
  EXPECT_TRUE(unset.errors()[0].message.contains("which has no default"))
      << unset.errors()[0].message;
  EXPECT_TRUE(unset.used_variables().empty());
}

// An imported manifest's outputs stay inside its prefix, and it can neither
// capture what its import sets nor declare a rule it was given again.
TEST(ManifestImported, RejectsWhatItsImportRulesOut) {
  const makebelieve::Manifest given = makebelieve::Manifest::parse(
      "!cc = run cc %in -o %out\n@/x/ = import x.makebelieve\n");
  ASSERT_TRUE(given.errors().empty()) << given.errors()[0].message;
  ASSERT_EQ(given.imports().size(), 1U);
  makebelieve::Manifest::Context context = blog_context();
  context.rules = given.imports()[0].rules;

  const std::vector<std::pair<std::string_view, std::string_view>> cases = {
      {"@/../escape.txt = run echo > %out\n", "is outside `@/blog/`"},
      {"@/../blogger/file = run echo > %out\n", "is outside `@/blog/`"},
      {"@/$css.txt = copy *{css}.txt\n", "which the import of its manifest"},
      {"!cc = run gcc %in -o %out\n", "manifest importing this one"},
      {"@/o.txt = run echo > %out\n    %cwd = sub\n", "only an import sets"},
  };
  for (const auto& [input, message] : cases) {
    const makebelieve::Manifest manifest =
        makebelieve::Manifest::parse(input, context);
    ASSERT_EQ(manifest.errors().size(), 1U) << input;
    EXPECT_TRUE(manifest.errors()[0].message.contains(message))
        << input << manifest.errors()[0].message;
    EXPECT_TRUE(manifest.rules().empty()) << input;
  }

  // The rules it is given, it can use.
  const makebelieve::Manifest using_one =
      makebelieve::Manifest::parse("@/a.o = !cc a.c\n", context);
  ASSERT_TRUE(using_one.errors().empty()) << using_one.errors()[0].message;
  ASSERT_EQ(using_one.rules().size(), 1U);
  EXPECT_EQ(using_one.rules()[0].command, "cc a.c -o %out");
  EXPECT_EQ(using_one.rules()[0].output, Path("blog/a.o"));
}

// An import names the directory of outputs the imported file's `@/` stands
// for and the file, relative to the importer's working directory, with the
// variables it sets for that file and the working directory it gives it.
TEST(ManifestImport, CollectsEachImport) {
  const makebelieve::Manifest manifest = makebelieve::Manifest::parse(
      "!cc = run cc %in -o %out\n"
      "@/ = import extra.makebelieve\n"
      "@/blog/ = import blog/build.makebelieve\n"
      "    css = @/style.css\n"
      "    %cwd = posts/\n"
      "@/$name/ = import posts/*{name}.makebelieve\n");
  ASSERT_TRUE(manifest.errors().empty()) << manifest.errors()[0].message;
  EXPECT_TRUE(manifest.rules().empty());
  ASSERT_EQ(manifest.imports().size(), 3U);

  const auto& root = manifest.imports()[0];
  EXPECT_EQ(root.prefix, Path());
  EXPECT_EQ(root.path, Path("extra.makebelieve"));
  EXPECT_FALSE(root.directory.has_value());
  EXPECT_TRUE(root.variables.empty());
  EXPECT_EQ(root.line, 2U);
  ASSERT_NE(root.rules, nullptr);

  const auto& blog = manifest.imports()[1];
  EXPECT_EQ(blog.prefix, Path("blog"));
  EXPECT_EQ(blog.path, Path("blog/build.makebelieve"));
  EXPECT_EQ(blog.directory, Path("posts"));
  ASSERT_EQ(blog.variables.size(), 1U);
  EXPECT_EQ(blog.variables.at("css").value, "@/style.css");
  EXPECT_EQ(blog.variables.at("css").line, 4U);
  EXPECT_FALSE(blog.variables.at("css").captured);
  EXPECT_EQ(blog.text, "@/blog/ = import blog/build.makebelieve");

  const auto& posts = manifest.imports()[2];
  ASSERT_TRUE(posts.is_pattern());
  EXPECT_EQ(posts.pattern->directory, Path("posts"));
  EXPECT_FALSE(posts.pattern->recursive);
  const auto matched =
      makebelieve::Manifest::instantiate(posts, "posts/2026-11-26.makebelieve");
  ASSERT_TRUE(matched.has_value());
  EXPECT_FALSE(matched->is_pattern());
  EXPECT_EQ(matched->prefix, Path("2026-11-26"));
  EXPECT_EQ(matched->path, Path("posts/2026-11-26.makebelieve"));
  ASSERT_EQ(matched->variables.size(), 1U);
  EXPECT_EQ(matched->variables.at("name").value, "2026-11-26");
  EXPECT_TRUE(matched->variables.at("name").captured);
  EXPECT_FALSE(makebelieve::Manifest::instantiate(posts, "posts/a.txt"));
}

// An imported manifest's imports are under its own prefix and relative to
// its own working directory, as its `%cwd` is, and its values may hand on
// what its own import set.
TEST(ManifestImport, NestsInsideItsOwnImport) {
  const makebelieve::Manifest manifest = makebelieve::Manifest::parse(
      "@/drafts/ = import drafts.makebelieve\n"
      "    css = $css\n"
      "    %cwd = ../drafts\n",
      blog_context());
  ASSERT_TRUE(manifest.errors().empty()) << manifest.errors()[0].message;
  ASSERT_EQ(manifest.imports().size(), 1U);
  const auto& drafts = manifest.imports()[0];
  EXPECT_EQ(drafts.prefix, Path("blog/drafts"));
  EXPECT_EQ(drafts.path, Path("posts/drafts.makebelieve"));
  EXPECT_EQ(drafts.directory, Path("drafts"));
  EXPECT_EQ(drafts.variables.at("css").value, "@/style.css");
  EXPECT_EQ(manifest.used_variables(),
            (std::set<std::string, std::less<>>{"css"}));
}

// An output may be imported, as a generated manifest - but not every output
// a pattern matches.
TEST(ManifestImport, ImportsAnOutput) {
  const makebelieve::Manifest manifest = makebelieve::Manifest::parse(
      "@/blog/ = import @/gen/blog.makebelieve\n"
      "@/drafts/ = import @/gen/drafts.makebelieve\n"
      "    %cwd = drafts\n");
  ASSERT_TRUE(manifest.errors().empty()) << manifest.errors()[0].message;
  ASSERT_EQ(manifest.imports().size(), 2U);
  EXPECT_EQ(manifest.imports()[0].prefix, Path("blog"));
  EXPECT_EQ(manifest.imports()[0].path, Path("@/gen/blog.makebelieve"));
  EXPECT_FALSE(manifest.imports()[0].directory.has_value());
  EXPECT_EQ(manifest.imports()[1].directory, Path("drafts"));

  // From a generated manifest, a relative path is beside it, among outputs.
  const makebelieve::Manifest nested = makebelieve::Manifest::parse(
      "@/more/ = import more.makebelieve\n", generated_context());
  ASSERT_TRUE(nested.errors().empty()) << nested.errors()[0].message;
  ASSERT_EQ(nested.imports().size(), 1U);
  EXPECT_EQ(nested.imports()[0].prefix, Path("blog/more"));
  EXPECT_EQ(nested.imports()[0].path, Path("@/gen/more.makebelieve"));
}

TEST(ManifestImport, RejectsMalformedImports) {
  const std::vector<std::pair<std::string_view, std::string_view>> cases = {
      {"@/blog = import blog.makebelieve\n", "ending in `/`"},
      {"@/blog/ = import\n", "has no path"},
      {"@/blog/ = import ../blog.makebelieve\n", "does not name a file"},
      {"@/$n/ = import @/gen/*{n}.makebelieve\n", "not supported yet"},
      {"@/blog/ = import *{n}.makebelieve\n", "never uses it in its path"},
      {"@/blog/ = import blog.makebelieve\n    %cwd = ..\n",
       "is not inside the manifest's directory"},
  };
  for (const auto& [input, message] : cases) {
    const makebelieve::Manifest manifest = makebelieve::Manifest::parse(input);
    ASSERT_EQ(manifest.errors().size(), 1U) << input;
    EXPECT_TRUE(manifest.errors()[0].message.contains(message))
        << input << manifest.errors()[0].message;
    EXPECT_TRUE(manifest.imports().empty()) << input;
  }
}

// Checked across every file's rules: a copy of an output declared in another
// file stands, one of an output nobody declares does not.
TEST(ManifestLink, ChecksCopiesAcrossFiles) {
  makebelieve::Manifest root = makebelieve::Manifest::parse(
      "@/style.css = copy style.css\n", makebelieve::Manifest::Context{});
  makebelieve::Manifest blog = makebelieve::Manifest::parse(
      "@/style.css = copy $css\n@/missing.css = copy @/nowhere.css\n",
      blog_context());
  ASSERT_TRUE(blog.errors().empty()) << blog.errors()[0].message;
  std::vector<makebelieve::Manifest::Rule> rules(root.rules().begin(),
                                                 root.rules().end());
  for (const auto& rule : blog.rules()) {
    rules.emplace_back(rule).file = "blog.makebelieve";
  }
  const std::vector<makebelieve::Manifest::Error> errors =
      makebelieve::Manifest::link(rules);
  ASSERT_EQ(errors.size(), 1U);
  EXPECT_EQ(errors[0].file, Path("blog.makebelieve"));
  EXPECT_EQ(errors[0].line, 2U);
  EXPECT_TRUE(errors[0].message.contains("which is not declared"));
  ASSERT_EQ(rules.size(), 2U);
  EXPECT_EQ(rules[1].output, Path("blog/style.css"));
  EXPECT_EQ(rules[1].command, "@/style.css");
}

// What a generated manifest may declare is not known until it is built, so a
// copy of anything beneath its directory stands; one of anything else does not.
TEST(ManifestLink, LeavesCopiesOfWhatAGeneratedManifestMayDeclare) {
  const makebelieve::Manifest manifest = makebelieve::Manifest::parse(
      "@/gen.makebelieve = run gen %out\n"
      "@/blog/ = import @/gen.makebelieve\n"
      "@/notes/ = import notes/build.makebelieve\n"
      "@/a.txt = copy @/blog/a.txt\n"
      "@/b.txt = copy @/blog\n"
      "@/c.txt = copy @/blogs/c.txt\n"
      "@/d.txt = copy @/notes/d.txt\n");
  ASSERT_EQ(manifest.errors().size(), 3U);
  EXPECT_EQ(manifest.errors()[0].line, 5U);
  EXPECT_EQ(manifest.errors()[1].line, 6U);
  EXPECT_EQ(manifest.errors()[2].line, 7U);
  EXPECT_EQ(manifest.rules().size(), 2U);
}

// Only patterns over outputs can make a cycle, so thousands of other rules
// cost nothing to check and leave the cycle's errors as they were.
TEST(ManifestLink, FindsACycleAmongThousandsOfRules) {
  constexpr std::size_t k_literals = 5000;
  std::string input = "@/a/$n.x = copy @/b/*{n}.y\n";
  for (std::size_t i = 0; i < k_literals; ++i) {
    input += std::format("@/x{} = run cc %out\n", i);
  }
  input +=
      "@/b/$n.y = copy @/a/*{n}.x\n"
      "@/c/$n.z = copy @/a/*{n}.x\n"
      "@/a/src/$n.x = copy src/*{n}.x\n";
  const makebelieve::Manifest manifest =
      makebelieve::Manifest::parse(input, makebelieve::Manifest::Context{});
  ASSERT_TRUE(manifest.errors().empty()) << manifest.errors()[0].message;
  std::vector<makebelieve::Manifest::Rule> rules(manifest.rules().begin(),
                                                 manifest.rules().end());
  ASSERT_EQ(rules.size(), k_literals + 4);

  const std::vector<makebelieve::Manifest::Error> errors =
      makebelieve::Manifest::link(rules);
  ASSERT_EQ(errors.size(), 2U);
  EXPECT_EQ(errors[0].line, 1U);
  EXPECT_EQ(errors[0].message,
            "`@/a/${n}.x` could produce its own sources, so its outputs would "
            "never end");
  EXPECT_EQ(errors[1].line, k_literals + 2);
  EXPECT_EQ(errors[1].message,
            "`@/b/${n}.y` could produce its own sources, so its outputs would "
            "never end");
  ASSERT_EQ(rules.size(), k_literals + 2);
  EXPECT_EQ(rules.front().output, Path("x0"));
  EXPECT_EQ(rules[k_literals].output, Path("c/${n}.z"));
  EXPECT_EQ(rules[k_literals + 1].output, Path("a/src/${n}.x"));
}

// A trailing `/**` makes the output a directory whose command writes it.
TEST(ManifestParse, ReadsADirectoryOutput) {
  const makebelieve::Manifest manifest = makebelieve::Manifest::parse(
      "@/lib/dist/** = run tsc --outDir %out\n@/a.txt = run echo > %out\n");
  ASSERT_TRUE(manifest.errors().empty()) << manifest.errors()[0].message;
  ASSERT_EQ(manifest.rules().size(), 2U);
  EXPECT_EQ(manifest.rules()[0].output, Path("lib/dist"));
  EXPECT_EQ(manifest.rules()[0].command, "tsc --outDir %out");
  EXPECT_TRUE(manifest.rules()[0].directory_output);
  EXPECT_FALSE(manifest.rules()[1].directory_output);
}

// Only a simple `run` rule can be a directory output, and nothing can be
// declared inside one.
TEST(ManifestParse, ExplainsEachDirectoryOutputMistake) {
  const std::vector<std::pair<std::string_view, std::string_view>> cases = {
      {"@/out/** = capture tsc\n", "must be assigned `run <command>`"},
      {"@/out/** = copy a.txt\n", "must be assigned `run <command>`"},
      {"@/out/** = status\n", "must be assigned `run <command>`"},
      {"@/out/** = import other.makebelieve\n", "not `/**`"},
      {"@/$x/** = run tsc src/*{x}.ts --outDir %out\n",
       "with a capture in its command"},
      {"@/out/**/a = run tsc %out\n", "has a `*` in its path"},
      {"@/** = run tsc %out\n", "has a `*` in its path"},
  };
  for (const auto& [input, message] : cases) {
    const makebelieve::Manifest manifest = makebelieve::Manifest::parse(input);
    ASSERT_EQ(manifest.errors().size(), 1U) << input;
    EXPECT_TRUE(manifest.errors()[0].message.contains(message))
        << input << manifest.errors()[0].message;
    EXPECT_TRUE(manifest.rules().empty()) << input;
  }

  const makebelieve::Manifest inside = makebelieve::Manifest::parse(
      "@/out/** = run tsc %out\n@/out/extra.js = run echo > %out\n");
  ASSERT_EQ(inside.errors().size(), 1U);
  EXPECT_TRUE(inside.errors()[0].message.contains("is inside the output"))
      << inside.errors()[0].message;

  const makebelieve::Manifest copied = makebelieve::Manifest::parse(
      "@/out/** = run tsc %out\n@/copy = copy @/out\n");
  ASSERT_EQ(copied.errors().size(), 1U);
  EXPECT_TRUE(
      copied.errors()[0].message.contains("which is a directory output"))
      << copied.errors()[0].message;
  EXPECT_EQ(copied.rules().size(), 1U);
}

// The `%build` of each output @a input declares, in order, having checked that
// it declares them without a problem.
std::vector<std::optional<BuildMode>> builds_of(
    std::string_view input,
    const makebelieve::Manifest::Context& context = {}) {
  const makebelieve::Manifest manifest =
      makebelieve::Manifest::parse(input, context);
  for (const makebelieve::Manifest::Error& error : manifest.errors()) {
    ADD_FAILURE() << input << error.line << ": " << error.message;
  }
  std::vector<std::optional<BuildMode>> builds;
  for (const makebelieve::Manifest::Rule& rule : manifest.rules()) {
    builds.push_back(rule.build);
  }
  return builds;
}

using Builds = std::vector<std::optional<BuildMode>>;

TEST(ManifestBuild, ReadsEachValue) {
  EXPECT_EQ(builds_of("@/a = run a %out\n    %build = requested\n"
                      "@/b = capture b\n\t%build=predicted\n"
                      "@/c = copy c.txt\n    %build = all\n"
                      "@/d = run d %out\n    %build = default\n"
                      "@/e = run e %out\n"
                      "@/f/** = run f %out\n    %build = all\n"
                      "@/g = status\n    %build = requested\n"),
            (Builds{BuildMode::requested, BuildMode::predicted, BuildMode::all,
                    std::nullopt, std::nullopt, BuildMode::all,
                    BuildMode::requested}));
}

// A rule's `%build` is the default for each output using it, which an output's
// own overrides - with `default`, for the mount's mode.
TEST(ManifestBuild, AnOutputOverridesItsRule) {
  EXPECT_EQ(builds_of("!cc = run cc $flags %in -o %out\n"
                      "    %build = requested\n"
                      "    flags = -O2\n"
                      "!ld = run ld %in -o %out\n"
                      "    %build = default\n"
                      "@/a.o = !cc a.c\n"
                      "@/b.o = !cc b.c\n    %build = default\n"
                      "@/c.o = !cc c.c\n    flags = -O0\n    %build = all\n"
                      "@/app = !ld a.o\n"
                      "@/lib = !ld b.o\n    %build = predicted\n"),
            (Builds{BuildMode::requested, std::nullopt, BuildMode::all,
                    std::nullopt, BuildMode::predicted}));
}

// It is no variable, so what the line says is as it would be without it - a
// `$$` is only a `$` on a line that sets or captures something.
TEST(ManifestBuild, LeavesTheCommandAlone) {
  const makebelieve::Manifest manifest = makebelieve::Manifest::parse(
      "@/a = run echo $$ $HOME > %out\n    %build = all\n");
  ASSERT_TRUE(manifest.errors().empty()) << manifest.errors()[0].message;
  ASSERT_EQ(manifest.rules().size(), 1U);
  EXPECT_EQ(manifest.rules()[0].command, "echo $$ $HOME > %out");
}

TEST(ManifestBuild, APatternGivesItToEachMatch) {
  const makebelieve::Manifest manifest = makebelieve::Manifest::parse(
      "!cc = run cc %in -o %out\n    %build = requested\n"
      "@/$name.o = !cc src/*{name}.c\n"
      "@/$name.txt = copy src/*{name}.md\n    %build = all\n");
  ASSERT_TRUE(manifest.errors().empty()) << manifest.errors()[0].message;
  ASSERT_EQ(manifest.rules().size(), 2U);
  const auto object =
      makebelieve::Manifest::instantiate(manifest.rules()[0], "src/a.c");
  ASSERT_TRUE(object.has_value());
  EXPECT_EQ(object->build, BuildMode::requested);
  const auto text =
      makebelieve::Manifest::instantiate(manifest.rules()[1], "src/a.md");
  ASSERT_TRUE(text.has_value());
  EXPECT_EQ(text->build, BuildMode::all);
}

// Its value may be a variable the import of its manifest sets, which counts as
// using that variable, and a rule from above the import brings its own.
TEST(ManifestBuild, TakesWhatItsImportSets) {
  const makebelieve::Manifest importer = makebelieve::Manifest::parse(
      "!cc = run cc %in -o %out\n    %build = requested\n"
      "@/x/ = import x.makebelieve\n    when = all\n");
  ASSERT_TRUE(importer.errors().empty()) << importer.errors()[0].message;
  ASSERT_EQ(importer.imports().size(), 1U);
  makebelieve::Manifest::Context context{
      .prefix = "x",
      .directory = {},
      .variables = {{"when", "all"}, {"usual", "default"}},
      .rules = importer.imports()[0].rules};
  constexpr std::string_view k_input =
      "!ld = run ld %in -o %out\n    %build = ${when}\n"
      "@/a = run a %out\n    %build = $when\n"
      "@/b.o = !cc b.c\n"
      "@/c.o = !cc c.c\n    %build = $usual\n"
      "@/d = !ld d.o\n";
  EXPECT_EQ(builds_of(k_input, context),
            (Builds{BuildMode::all, BuildMode::requested, std::nullopt,
                    BuildMode::all}));
  EXPECT_EQ(makebelieve::Manifest::parse(k_input, context).used_variables(),
            (std::set<std::string, std::less<>>{"usual", "when"}));

  context.variables["when"] = "sometimes";
  const makebelieve::Manifest bad = makebelieve::Manifest::parse(
      "@/a = run a %out\n    %build = $when\n", context);
  ASSERT_EQ(bad.errors().size(), 1U);
  EXPECT_EQ(bad.errors()[0].line, 2U);
  EXPECT_TRUE(bad.errors()[0].message.contains("not `sometimes`"))
      << bad.errors()[0].message;
}

TEST(ManifestBuild, RejectsMistakesOnTheirOwnLine) {
  struct Case {
    std::string_view input;
    std::size_t line;
    std::string_view message;
  };
  const std::vector<Case> cases = {
      {"@/a = run a %out\n    %build = once\n", 2, "not `once`"},
      {"@/a = run a %out\n    %build = All\n", 2, "not `All`"},
      {"@/a = run a %out\n    %build =\n", 2, "not ``"},
      {"@/a = run a %out\n    %build = $when\n", 2, "not `$when`"},
      {"@/a = run a %out\n    %build\n", 2, "expected `<variable> = <value>`"},
      {"@/a = run a %out\n    %build = all\n    %build = all\n", 3,
       "`%build` is already set"},
      {"!r = run a %out\n    %build = never\n", 2, "not `never`"},
      {"!r = run a %out\n    %build = all\n    %build = default\n", 3,
       "`%build` is already set"},
      {"@/a/ = import a.makebelieve\n    %build = all\n", 2,
       "an import cannot set `%build`"},
  };
  for (const auto& [input, line, message] : cases) {
    const makebelieve::Manifest manifest = makebelieve::Manifest::parse(input);
    ASSERT_EQ(manifest.errors().size(), 1U) << input;
    EXPECT_EQ(manifest.errors()[0].line, line) << input;
    EXPECT_TRUE(manifest.errors()[0].message.contains(message))
        << input << manifest.errors()[0].message;
    EXPECT_TRUE(manifest.rules().empty()) << input;
    EXPECT_TRUE(manifest.imports().empty()) << input;
  }
}

}  // namespace
