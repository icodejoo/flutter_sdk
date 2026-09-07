// Copyright (c) 2021, the Dart project authors.  Please see the AUTHORS file
// for details. All rights reserved. Use of this source code is governed by a
// BSD-style license that can be found in the LICENSE file.

#include "bin/error_exit.h"
#include "bin/file.h"
#include "bin/snapshot_utils.h"

#include "bin/options.h"
#include "bin/platform.h"

#if defined(TARGET_ARCH_IS_64_BIT) && defined(DART_PRECOMPILED_RUNTIME)
#define SUPPORT_ANALYZE_SNAPSHOT
#endif

#ifdef SUPPORT_ANALYZE_SNAPSHOT
#include "include/analyze_snapshot_api.h"
#endif

namespace dart {
namespace bin {
#ifdef SUPPORT_ANALYZE_SNAPSHOT
// --compute_dd_table and --dd_max_bytes are deliberately absent from
// PrintUsage, because they are absent from THEIR --help too: it documents six
// Shorebird flags and these two are not among them (they were found with
// `strings`). analyze_snapshot_help_check.sh diffs the two help texts, so
// documenting a flag they leave undocumented would register there as a
// divergence.
// flutter_hot_patcher: --dump_object_pool_link_data is a STRING option and
// --dump_object_pool is a BOOL one. Measured against their own binary, because
// the string table cannot answer this -- task 18 established that --sdk_version
// is registered and has no bare-name string either:
//
//   theirs --dump_object_pool_link_data      -> Unrecognized flags: ...
//   theirs --dump_object_pool_link_data=P    -> Snapshot file does not exist
//   theirs --dump_object_pool_link_data=     -> Empty value for option ...
//   theirs --dump_object_pool                -> Snapshot file does not exist
//   theirs --dump_object_pool=P              -> Non-empty value for option ...
//
// So unlike --no_pp_hash neither of these is a dead flag: both are registered,
// and the first carries its own output path instead of using --out.
#define STRING_OPTIONS_LIST(V)                                                 \
  V(out, out_path)                                                             \
  V(compute_dd_table, compute_dd_table_path)                                   \
  V(dd_max_bytes, dd_max_bytes_arg)                                            \
  V(dump_object_pool_link_data, dump_object_pool_link_data_path)

#define BOOL_OPTIONS_LIST(V)                                                   \
  V(help, help)                                                                \
  V(sdk_version, sdk_version)                                                  \
  V(shorebird, shorebird_mode)                                                 \
  V(dump_class_table, dump_class_table)                                        \
  V(dump_blobs, dump_blobs)                                                    \
  V(dump_object_pool, dump_object_pool)                                        \
  V(disassemble, disassemble_mode)

#define STRING_OPTION_DEFINITION(flag, variable)                               \
  static const char* variable = nullptr;                                       \
  DEFINE_STRING_OPTION(flag, variable)
STRING_OPTIONS_LIST(STRING_OPTION_DEFINITION)
#undef STRING_OPTION_DEFINITION

#define BOOL_OPTION_DEFINITION(flag, variable)                                 \
  static bool variable = false;                                                \
  DEFINE_BOOL_OPTION(flag, variable)
BOOL_OPTIONS_LIST(BOOL_OPTION_DEFINITION)
#undef BOOL_OPTION_DEFINITION

// clang-format off
static void PrintUsage() {
  Syslog::PrintErr(
"Usage: analyze_snapshot [<vm-flags>] [<options>] <snapshot_data>            \n"
"                                                                            \n"
"Common options:                                                             \n"
"--help                                                                      \n"
"  Display this message.                                                     \n"
"--sdk_version                                                               \n"
"  Print the SDK version.                                                    \n"
"--out                                                                       \n"
"  Path to generate the analysis results JSON.                               \n"
"  This is used for the first step of linking to find Object Pool mappings.  \n"
// Their separator here is a bare newline, not a line padded to 76 like every
// other one. Measured, not guessed -- the check compares trailing whitespace.
"\n"
"Shorebird options:                                                          \n"
"--shorebird                                                                 \n"
"  Produce Shorebird formatted JSON, requires --out.                         \n"
// Documented and deliberately NOT registered, because that is what theirs
// does. Measured behaviourally rather than inferred: of the six Shorebird
// flags their help lists beyond --shorebird, five are consumed by their option
// parser and this one is not -- it falls through to Dart_SetVMFlags, which
// rejects it with "Unrecognized flags: pp_hash". Our binary already produced
// that same message for the same input before this line was added, so
// reproducing --no_pp_hash faithfully means printing it and nothing else.
//
// ⚠️ Do not "fix" this by registering it. A registered --no_pp_hash would be a
// divergence from them, not a feature.
//
// This is the same species as print_dispatch_table_debug_info_to, which is a
// dead flag in their gen_snapshot, though more degenerate: that one is at
// least declared, and this one is help text with nothing behind it.
"--no_pp_hash                                                                \n"
"  Ignore PP offsets when computing subgraph hashes.                         \n"
"--dump_object_pool_link_data                                                \n"
"  Dump object pool link data as a binary file                               \n"
"--dump_blobs                                                                \n"
"  Dump the four snapshot regions as a single concatenated blob.             \n"
"  Used by Shorebird's patch tool for avoiding Mach-O/ELF differences.       \n"
"--dump_object_pool                                                          \n"
"  Dump the object pool as JSON for debugging.                               \n"
"--dump_class_table                                                          \n"
"  Dump the class table as JSON for debugging.                               \n"
// --disassemble is registered, despite the VM owning a flag of the same name,
// because that is precisely what theirs does. The collision is not a reason to
// abstain -- it is the observable behaviour, and it was measured on their binary
// rather than reasoned about:
//
//   theirs --disassemble             -> --shorebird JSON grows 698828 -> 1894974
//   theirs --disassemble=true        -> 698828 bytes, i.e. NO effect
//   theirs --no_disassemble          -> 698828 bytes
//   theirs --definitely_not_a_flag   -> Unrecognized flags: ...
//
// That third and fourth line are the whole argument. A VM bool flag accepts the
// "=true" spelling; dart_bin's DEFINE_BOOL_OPTION matches only the bare token.
// Since the bare token acts and "=true" does not, the consumer is their own
// option parser, not the VM -- so theirs takes the bare spelling away from the
// VM too, and "=true" still reaches it. Registering here reproduces both halves.
//
// Nothing is actually lost to the VM: analyze_snapshot loads an AOT snapshot and
// compiles nothing, so FLAG_disassemble has no code to act on here.
//
// The variable is named disassemble_mode for the same reason shorebird_mode is:
// the flag name is the contract, the C++ identifier is not.
"--disassemble                                                               \n"
"  Include disassembly in the JSON output. Off by default.                   \n"
// Their block ends with a bare newline, like the one above --out. Taken from
// their bytes, not assumed.
"\n"
"If omitting [<vm-flags>] the VM parsing the snapshot is created with the    \n"
"following default flags:                                                    \n"
"--enable_mirrors=false                                                      \n"
"--background_compilation                                                    \n"
"--precompilation                                                            \n"
"                                                                            \n"
"\n");
}
// clang-format on

const uint8_t* vm_snapshot_data = nullptr;
const uint8_t* vm_snapshot_instructions = nullptr;
const uint8_t* vm_isolate_data = nullptr;
const uint8_t* vm_isolate_instructions = nullptr;

// Parse out the command line arguments. Returns -1 if the arguments
// are incorrect, 0 otherwise.
static int ParseArguments(int argc,
                          char** argv,
                          CommandLineOptions* vm_options,
                          CommandLineOptions* inputs) {
  // Skip the binary name.
  int i = 1;

  // Parse out the vm options.
  while ((i < argc) && OptionProcessor::IsValidShortFlag(argv[i])) {
    if (OptionProcessor::TryProcess(argv[i], vm_options)) {
      i += 1;
      continue;
    }
    vm_options->AddArgument(argv[i]);
    i += 1;
  }

  // Parse out remaining inputs.
  while (i < argc) {
    inputs->AddArgument(argv[i]);
    i++;
  }

  if (help) {
    PrintUsage();
    Platform::Exit(0);
  } else if (sdk_version) {
    Syslog::PrintErr("Dart SDK version: %s\n", Dart_VersionString());
    Platform::Exit(0);
  }

  // Verify consistency of arguments.
  if (inputs->count() < 1) {
    Syslog::PrintErr("At least one input is required\n");
    return -1;
  }
  return 0;
}

PRINTF_ATTRIBUTE(1, 2) static void PrintErrAndExit(const char* format, ...) {
  va_list args;
  va_start(args, format);
  Syslog::VPrintErr(format, args);
  va_end(args);

  Dart_ExitScope();
  Dart_ShutdownIsolate();
  exit(kErrorExitCode);
}

static File* OpenFile(const char* filename) {
  File* file = File::Open(nullptr, filename, File::kWriteTruncate);
  if (file == nullptr) {
    PrintErrAndExit("Error: Unable to write file: %s\n\n", filename);
  }
  return file;
}

static void WriteFile(const char* filename,
                      const char* buffer,
                      const intptr_t size) {
  File* file = OpenFile(filename);
  RefCntReleaseScope<File> rs(file);
  if (!file->WriteFully(buffer, size)) {
    PrintErrAndExit("Error: Unable to write file: %s\n\n", filename);
  }
}

int RunAnalyzer(int argc, char** argv) {
  // Constant mirrors gen_snapshot binary, subject to change.
  const int EXTRA_VM_ARGUMENTS = 7;
  CommandLineOptions vm_options(argc + EXTRA_VM_ARGUMENTS);
  CommandLineOptions inputs(argc);
  // Parse command line arguments.
  if (ParseArguments(argc, argv, &vm_options, &inputs) < 0) {
    PrintUsage();
    return kErrorExitCode;
  }
  // --compute_dd_table writes its own file and needs no --out. That is not a
  // convenience: theirs is invoked exactly that way
  //   analyze_snapshot --compute_dd_table=base.ddtable base.so
  // and requiring --out here would reject a command line theirs accepts.
  // --dump_object_pool_link_data joins them for the same reason: their own
  // pipeline invokes it as
  //   analyze_snapshot --dump_object_pool_link_data=base.op base.so
  // with no --out at all. Measured -- that command line succeeds against their
  // binary, and it is the one dd_pipeline.sh in the research tree drives.
  if (out_path == nullptr && compute_dd_table_path == nullptr &&
      dump_object_pool_link_data_path == nullptr) {
    Syslog::PrintErr("No output path provided.\n");
    return kErrorExitCode;
  }

  // Their own error message names the default: "Omit the flag to use the
  // default of 10000 bytes."
  int64_t dd_max_bytes = 10000;
  if (dd_max_bytes_arg != nullptr) {
    char* end = nullptr;
    const int64_t parsed = strtoll(dd_max_bytes_arg, &end, 10);
    if (end == dd_max_bytes_arg || *end != '\0' || parsed < 0) {
      Syslog::PrintErr("Error: --dd_max_bytes must be a non-negative integer\n");
      return kErrorExitCode;
    }
    dd_max_bytes = parsed;
  }

  // Initialize VM with default flags if none are provided.
  // TODO(#47924): Implement auto-parsing of flags from the snapshot file.
  if (vm_options.count() == 0) {
    vm_options.AddArgument("--enable_mirrors=false");
    vm_options.AddArgument("--background_compilation");
    vm_options.AddArgument("--precompilation");
  }

  char* error = Dart_SetVMFlags(vm_options.count(), vm_options.arguments());
  if (error != nullptr) {
    Syslog::PrintErr("Setting VM flags failed: %s\n", error);
    free(error);
    return kErrorExitCode;
  }

  const char* script_name = nullptr;
  script_name = inputs.GetArgument(0);

  auto* const app_snapshot = Snapshot::TryReadAppSnapshot(
      script_name, /*force_load_from_memory=*/true);
  if (app_snapshot == nullptr) {
    Syslog::PrintErr("Cannot load snapshot file.\n");
    return kErrorExitCode;
  }
  app_snapshot->SetBuffers(&vm_snapshot_data, &vm_snapshot_instructions,
                           &vm_isolate_data, &vm_isolate_instructions);
  intptr_t vm_snapshot_data_size = 0;
  intptr_t vm_isolate_data_size = 0;
  app_snapshot->SetDataSizes(&vm_snapshot_data_size, &vm_isolate_data_size);

  // Begin initialization
  Dart_InitializeParams init_params = {};
  memset(&init_params, 0, sizeof(init_params));
  init_params.version = DART_INITIALIZE_PARAMS_CURRENT_VERSION;
  init_params.vm_snapshot_data = vm_snapshot_data;
  init_params.vm_snapshot_instructions = vm_snapshot_instructions;

  init_params.file_open = DartUtils::OpenFile;
  init_params.file_read = DartUtils::ReadFile;
  init_params.file_write = DartUtils::WriteFile;
  init_params.file_close = DartUtils::CloseFile;
  init_params.entropy_source = DartUtils::EntropySource;

  error = Dart_Initialize(&init_params);
  if (error != nullptr) {
    Syslog::PrintErr("VM initialization failed: %s\n", error);
    free(error);
    return kErrorExitCode;
  }

  auto isolate_group_data = std::unique_ptr<IsolateGroupData>(
      new IsolateGroupData(nullptr, nullptr, nullptr, nullptr, false));

  Dart_IsolateFlags isolate_flags;
  Dart_IsolateFlagsInitialize(&isolate_flags);

  Dart_CreateIsolateGroup(nullptr, nullptr, vm_isolate_data,
                          vm_isolate_instructions, &isolate_flags,
                          isolate_group_data.get(),
                          /*isolate_data=*/nullptr, &error);

  if (error != nullptr) {
    Syslog::PrintErr("Dart_CreateIsolateGroup Error: %s\n", error);
    free(error);
    return kErrorExitCode;
  }

  dart::snapshot_analyzer::Dart_SnapshotAnalyzerInformation info = {
      vm_snapshot_data, vm_snapshot_instructions, vm_isolate_data,
      vm_isolate_instructions, vm_snapshot_data_size, vm_isolate_data_size};

  char* out = nullptr;
  intptr_t out_len = 0;

  Dart_EnterScope();
  // --compute_dd_table has its own destination, so it is not part of the
  // either/or below: theirs accepts it alongside --out and the other dumps.
  if (compute_dd_table_path != nullptr) {
    char* dd = nullptr;
    intptr_t dd_len = 0;
    Dart_ComputeDDTable(info, dd_max_bytes, &dd, &dd_len);
    WriteFile(compute_dd_table_path, dd, dd_len);
    free(dd);
  }
  // Same shape: --dump_object_pool_link_data carries its own path.
  if (dump_object_pool_link_data_path != nullptr) {
    char* op = nullptr;
    intptr_t op_len = 0;
    Dart_DumpObjectPool(info, &op, &op_len);
    WriteFile(dump_object_pool_link_data_path, op, op_len);
    free(op);
  }
  if (out_path != nullptr) {
    if (dump_blobs) {
      Dart_DumpBlobs(info, &out, &out_len);
    } else if (dump_object_pool) {
      Dart_DumpObjectPoolAsJson(info, &out, &out_len);
    } else if (dump_class_table) {
      Dart_DumpClassTableAsJson(info, &out, &out_len);
    } else if (shorebird_mode) {
      Dart_DumpSnapshotInformationShorebirdAsJson(info, &out, &out_len,
                                                  disassemble_mode);
    } else {
      // --disassemble is deliberately NOT forwarded here. Theirs ignores it
      // outside --shorebird: their plain JSON is 878599 bytes with the flag and
      // 878599 without, byte for byte identical.
      Dart_DumpSnapshotInformationAsJson(info, &out, &out_len);
    }
    WriteFile(out_path, out, out_len);
  }

  // Since ownership of the JSON buffer is ours, free before we exit.
  free(out);

  Dart_ExitScope();
  Dart_ShutdownIsolate();
  // Delete the returned AppSnapshot to avoid leaks.
  delete app_snapshot;
  return 0;
}
#endif
}  // namespace bin
}  // namespace dart

int main(int argc, char** argv) {
#ifdef SUPPORT_ANALYZE_SNAPSHOT
  return dart::bin::RunAnalyzer(argc, argv);
#else
  dart::Syslog::PrintErr("Unsupported platform.\n");
  dart::Syslog::PrintErr(
      "Requires SDK with following "
      "flags:\n\tTARGET_ARCH_IS_64_BIT\n\tDART_PRECOMPILED_RUNTIME");
  return dart::bin::kErrorExitCode;
#endif
}
