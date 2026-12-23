//===--- BackgroundIndexBenchmark.cpp ---------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Measures indexing a project, loading its index again, and editing a source
// file or a header. Generates the project in a temporary directory, with its
// files spread over the given number of directories. With symlink:1, the
// compilation database and the editor refer to it through a symlink.
//
// Also reports how often clangd uses the file system, which matters more than
// the times if the file system is slow. The numbers are averages per iteration
// and do not include reading and writing of index shards. "views" is the number
// of times that clangd started to use the file system. Each resolves the
// working directory, which is not included in "realpath".
//
//===----------------------------------------------------------------------===//

#include "../ClangdServer.h"
#include "../GlobalCompilationDatabase.h"
#include "../index/Background.h"
#include "../support/ThreadsafeFS.h"
#include "benchmark/benchmark.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/VirtualFileSystem.h"
#include "llvm/Support/raw_ostream.h"
#include <atomic>
#include <cstdlib>
#include <string>
#include <vector>

namespace clang {
namespace clangd {
namespace {

constexpr unsigned NumSources = 24;
constexpr unsigned NumHeaders = 200;
constexpr double TimeoutSeconds = 300;

void check(std::error_code EC, llvm::StringRef Action) {
  if (!EC)
    return;
  llvm::errs() << "Error: cannot " << Action << ": " << EC.message() << "\n";
  exit(1);
}

// Counts the file system calls made by clangd.
class CountingFS : public ThreadsafeFS {
public:
  void reset() { RealPaths = Stats = Opens = Views = 0; }
  void report(benchmark::State &State) const {
    auto PerIteration = [](unsigned N) {
      return benchmark::Counter(N, benchmark::Counter::kAvgIterations);
    };
    State.counters["realpath"] = PerIteration(RealPaths);
    State.counters["stat"] = PerIteration(Stats);
    State.counters["open"] = PerIteration(Opens);
    State.counters["views"] = PerIteration(Views);
  }

private:
  class CountingVFS : public llvm::vfs::ProxyFileSystem {
  public:
    CountingVFS(const CountingFS &Parent)
        : ProxyFileSystem(llvm::vfs::createPhysicalFileSystem()),
          Parent(Parent) {}
    std::error_code getRealPath(const llvm::Twine &Path,
                                llvm::SmallVectorImpl<char> &Output) override {
      ++Parent.RealPaths;
      return ProxyFileSystem::getRealPath(Path, Output);
    }
    llvm::ErrorOr<llvm::vfs::Status> status(const llvm::Twine &Path) override {
      ++Parent.Stats;
      return ProxyFileSystem::status(Path);
    }
    llvm::ErrorOr<std::unique_ptr<llvm::vfs::File>>
    openFileForRead(const llvm::Twine &Path) override {
      ++Parent.Opens;
      return ProxyFileSystem::openFileForRead(Path);
    }

  private:
    const CountingFS &Parent;
  };

  llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem> viewImpl() const override {
    ++Views;
    return llvm::makeIntrusiveRefCnt<CountingVFS>(*this);
  }

  mutable std::atomic<unsigned> RealPaths = {0}, Stats = {0}, Opens = {0},
                                Views = {0};
};

// A project of sources that include all headers, most of them indirectly.
class Project {
public:
  Project(bool Symlink, unsigned NumDirs) {
    check(llvm::sys::fs::createUniqueDirectory("clangd-benchmark", Root),
          "create directory");
    // The temporary directory may itself be below a symlink, as on macOS.
    check(llvm::sys::fs::real_path(llvm::Twine(Root), Root),
          "resolve directory");
    check(llvm::sys::fs::create_directory(path("real")), "create directory");
    if (Symlink)
      check(llvm::sys::fs::create_link(path("real"), path("link")),
            "create symlink");

    auto Dir = [&](unsigned I) { return "dir" + std::to_string(I % NumDirs); };
    for (unsigned I = 0; I < NumDirs; ++I)
      check(llvm::sys::fs::create_directory(path("real/" + Dir(I))),
            "create directory");
    auto Header = [&](unsigned I) {
      return Dir(I) + "/h" + std::to_string(I) + ".h";
    };
    // The path that the compilation database and the editor use.
    std::string Prefix = Symlink ? "link/" : "real/";

    for (unsigned I = 0; I < NumHeaders; ++I) {
      std::string N = std::to_string(I);
      HeaderCode = "#pragma once\n";
      for (unsigned Distance = 10; Distance <= 50 && Distance <= I;
           Distance += 10)
        HeaderCode += "#include <" + Header(I - Distance) + ">\n";
      HeaderCode += "inline int f" + N + "() { return " + N + "; }\n";
      HeaderCode += "struct S" + N + " { int Member; void method(); };\n";
      write("real/" + Header(I), HeaderCode);
      HeaderPath = path(Prefix + Header(I));
    }
    for (unsigned I = 0; I < NumSources; ++I) {
      std::string N = std::to_string(I);
      SourceCode.clear();
      for (unsigned J = NumHeaders - 10; J < NumHeaders; ++J)
        SourceCode += "#include <" + Header(J) + ">\n";
      SourceCode += "int source" + N + "() { return f" +
                    std::to_string(NumHeaders - 1) + "(); }\n";
      std::string Source = Dir(I) + "/s" + N + ".cpp";
      write("real/" + Source, SourceCode);

      tooling::CompileCommand Cmd;
      Cmd.Filename = path(Prefix + Source);
      Cmd.Directory = Root.str().str();
      Cmd.CommandLine = {"clang++", "-nostdinc", "-I" + path(Prefix),
                         Cmd.Filename};
      CDB.setCompileCommand(Cmd.Filename, Cmd);
      Sources.push_back(Cmd.Filename);
    }
  }
  ~Project() { llvm::sys::fs::remove_directories(Root); }

  void removeIndex() {
    check(llvm::sys::fs::remove_directories(path(".cache"),
                                            /*IgnoreErrors=*/false),
          "remove index");
  }

  // Indexes all files, or loads the index if there is one.
  // Returns the number of files that were indexed.
  unsigned index() {
    std::atomic<unsigned> NumTasks = {0};
    BackgroundIndex::Options Opts;
    Opts.IndexingPriority = llvm::ThreadPriority::Default;
    Opts.OnProgress = [&](BackgroundQueue::Stats S) { NumTasks = S.Enqueued; };
    BackgroundIndex Index(
        FS, CDB,
        BackgroundIndexStorage::createDiskBackedStorageFactory(
            [this](PathRef) { return ProjectInfo{Root.str().str()}; }),
        std::move(Opts));
    Index.enqueue(Sources);
    if (!Index.blockUntilIdleForTest(TimeoutSeconds))
      check(std::make_error_code(std::errc::timed_out), "index project");
    return NumTasks - 1; // One task loads the shards.
  }

  OverlayCDB CDB{/*Base=*/nullptr};
  CountingFS FS;
  std::vector<std::string> Sources;
  // The contents of the last source file and the last header, which it
  // includes.
  std::string SourceCode, HeaderCode;
  std::string HeaderPath;

private:
  std::string path(llvm::StringRef Rel) const {
    llvm::SmallString<256> Result = Root;
    llvm::sys::path::append(Result, Rel);
    return Result.str().str();
  }
  void write(llvm::StringRef Rel, llvm::StringRef Contents) {
    std::error_code EC;
    llvm::raw_fd_ostream OS(path(Rel), EC);
    check(EC, "write file");
    OS << Contents;
  }

  llvm::SmallString<256> Root;
};

static void indexProject(benchmark::State &State) {
  Project P(/*Symlink=*/State.range(0), /*NumDirs=*/State.range(1));
  for (auto _ : State) {
    State.PauseTiming();
    P.removeIndex();
    State.ResumeTiming();
    if (P.index() != NumSources)
      State.SkipWithError("not all files were indexed");
  }
  P.FS.report(State);
}

static void loadIndex(benchmark::State &State) {
  Project P(/*Symlink=*/State.range(0), /*NumDirs=*/State.range(1));
  P.index();
  P.FS.reset();
  for (auto _ : State)
    if (P.index() != 0)
      State.SkipWithError("files were indexed again");
  P.FS.report(State);
}

static void edit(benchmark::State &State, bool EditHeader) {
  Project P(/*Symlink=*/State.range(0), /*NumDirs=*/State.range(1));
  ClangdServer Server(P.CDB, P.FS, ClangdServer::optsForTest());
  auto Update = [&](llvm::StringRef Path, llvm::StringRef Code) {
    Server.addDocument(Path, Code, "null", WantDiagnostics::Yes);
    if (!Server.blockUntilIdleForTest(TimeoutSeconds))
      State.SkipWithError("timed out");
  };
  // Builds the preambles. The header uses the compile command of the source.
  Update(P.Sources.back(), P.SourceCode);
  if (EditHeader)
    Update(P.HeaderPath, P.HeaderCode);
  const std::string &Path = EditHeader ? P.HeaderPath : P.Sources.back();
  const std::string &Code = EditHeader ? P.HeaderCode : P.SourceCode;
  P.FS.reset();
  unsigned Version = 0;
  for (auto _ : State)
    Update(Path, Code + "int edit" + std::to_string(Version++) + ";\n");
  P.FS.report(State);
}
static void editSource(benchmark::State &State) {
  edit(State, /*EditHeader=*/false);
}
static void editHeader(benchmark::State &State) {
  edit(State, /*EditHeader=*/true);
}

#define CLANGD_BENCHMARK(Name)                                                 \
  BENCHMARK(Name)                                                              \
      ->ArgNames({"symlink", "dirs"})                                          \
      ->ArgsProduct({{0, 1}, {1, 50}})                                         \
      ->UseRealTime()                                                          \
      ->Unit(benchmark::kMillisecond)
CLANGD_BENCHMARK(indexProject);
CLANGD_BENCHMARK(loadIndex);
CLANGD_BENCHMARK(editSource);
CLANGD_BENCHMARK(editHeader);

} // namespace
} // namespace clangd
} // namespace clang

BENCHMARK_MAIN();
