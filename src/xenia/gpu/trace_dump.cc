/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/gpu/trace_dump.h"

#include <cstdio>

#include "third_party/stb/stb_image_write.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/profiling.h"
#include "xenia/base/string.h"
#include "xenia/base/threading.h"
#include "xenia/gpu/command_processor.h"
#include "xenia/gpu/gpu_flags.h"
#include "xenia/gpu/graphics_system.h"
#include "xenia/memory.h"
#include "xenia/ui/file_picker.h"
#include "xenia/ui/presenter.h"
#include "xenia/ui/window.h"
#include "xenia/xbox.h"

#if XE_PLATFORM_WIN32
#include "xenia/base/platform_win.h"
#else
#include <ctime>
#endif  // XE_PLATFORM_WIN32

#define STB_IMAGE_WRITE_IMPLEMENTATION
#undef _CRT_SECURE_NO_WARNINGS
#undef _CRT_NONSTDC_NO_DEPRECATE
#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#endif
#include "third_party/stb/stb_image_write.h"
#ifdef __clang__
#pragma clang diagnostic pop
#endif

DEFINE_path(target_trace_file, "", "Specifies the trace file to load.",
            "GPU.Debug");
DEFINE_path(trace_dump_path, "", "Output path for dumped files.", "GPU.Debug");

DEFINE_uint32(trace_dump_interval, 0,
              "Also dump an image every N replayed frames, named with the "
              "frame index. 0 dumps only the final frame.",
              "GPU.Debug");

DEFINE_uint32(trace_dump_from, 0,
              "First frame index trace_dump_interval applies to.", "GPU.Debug");

DEFINE_uint32(trace_dump_to, 0,
              "Last frame index trace_dump_interval applies to. 0 means "
              "no upper bound.",
              "GPU.Debug");

DEFINE_int32(trace_dump_stop_command, -1,
             "Stop the frame named by trace_dump_edram_frame after this "
             "command index instead of playing it whole. -1 plays it whole.",
             "GPU.Debug");

DEFINE_int32(trace_dump_edram_frame, -1,
             "Write the EDRAM contents to <output>_edram.bin once this "
             "replayed frame has played, honouring trace_dump_stop_command. "
             "-1 disables.",
             "GPU.Debug");

DEFINE_int32(trace_dump_trace_frame, -1,
             "Write a single-frame trace of this replayed frame, which "
             "carries an EDRAM snapshot taken before it. -1 disables.",
             "GPU.Debug");

DEFINE_int32(trace_dump_capture_frame, -1,
             "Wrap the RenderDoc host capture around just this frame "
             "instead of the whole replay. -1 keeps the whole replay.",
             "GPU.Debug");

DEFINE_int32(trace_dump_memory_frame, -1,
             "After replaying this frame, write guest physical memory to "
             "<output>_mem.bin for byte comparison. -1 disables.",
             "GPU.Debug");

DEFINE_uint32(trace_dump_memory_size, 0x20000000,
              "Bytes of guest physical memory to write out.", "GPU.Debug");

DEFINE_uint32(trace_dump_memory_base, 0,
              "Guest physical address the memory dump starts at.", "GPU.Debug");

DEFINE_bool(trace_dump_memory_series, false,
            "Also write guest memory alongside every image dumped by "
            "trace_dump_interval.",
            "GPU.Debug");

DEFINE_uint32(trace_dump_benchmark, 0,
              "Replay the trace this many more times and write the GPU and CPU "
              "time of each replay to <output>_benchmark.csv. 0 disables.",
              "GPU.Debug");

namespace xe {
namespace gpu {

using namespace xe::gpu::xenos;

TraceDump::TraceDump() = default;

TraceDump::~TraceDump() = default;

int TraceDump::Main(const std::vector<std::string>& args) {
  // Grab path from the flag or unnamed argument.
  std::filesystem::path path;
  std::filesystem::path output_path;
  if (!cvars::target_trace_file.empty()) {
    // Passed as a named argument.
    // TODO(benvanik): find something better than gflags that supports
    // unicode.
    path = cvars::target_trace_file;
  } else if (args.size() >= 2) {
    // Passed as an unnamed argument.
    path = xe::to_path(args[1]);

    if (args.size() >= 3) {
      output_path = xe::to_path(args[2]);
    }
  }

  if (path.empty()) {
    XELOGE("No trace file specified");
    return 5;
  }

  // Normalize the path and make absolute.
  auto abs_path = std::filesystem::absolute(path);
  XELOGI("Loading trace file {}...", xe::strip_pii(xe::path_to_utf8(abs_path)));

  if (!Setup()) {
    XELOGE("Unable to setup trace dump tool");
    return 4;
  }
  if (!Load(std::move(abs_path))) {
    XELOGE("Unable to load trace file; not found?");
    return 5;
  }

  // Root file name for outputs.
  if (output_path.empty()) {
    base_output_path_ = cvars::trace_dump_path;
    auto output_name = path.filename().replace_extension();

    base_output_path_ = base_output_path_ / output_name;
  } else {
    base_output_path_ = output_path;
  }

  // Ensure output path exists.
  xe::filesystem::CreateParentFolder(base_output_path_);

  return Run();
}

bool TraceDump::Setup() {
  // Captures don't wait for pipelines being created asynchronously, so draws
  // using them would be missing from the output, which would also vary
  // between runs.
  cvars::async_shader_compilation = false;

  // Create the emulator but don't initialize so we can setup the window.
  emulator_ = std::make_unique<Emulator>("", "", "", "");
  X_STATUS result = emulator_->Setup(
      nullptr, nullptr, false, nullptr,
      [this]() { return CreateGraphicsSystem(); }, nullptr);
  if (XFAILED(result)) {
    XELOGE("Failed to setup emulator: {:08X}", result);
    return false;
  }
  // Setup only stores the factories; the graphics system is created here.
  result = emulator_->SetupSubsystems();
  if (XFAILED(result)) {
    XELOGE("Failed to setup emulator subsystems: {:08X}", result);
    return false;
  }
  graphics_system_ = emulator_->graphics_system();
  player_ = std::make_unique<TracePlayer>(graphics_system_);
  return true;
}

bool TraceDump::Load(const std::filesystem::path& trace_file_path) {
  trace_file_path_ = trace_file_path;

  if (!player_->Open(xe::path_to_utf8(trace_file_path_))) {
    XELOGE("Could not load trace file");
    return false;
  }

  return true;
}

bool TraceDump::CaptureToPng(const std::filesystem::path& png_path) {
  ui::Presenter* presenter = graphics_system_->presenter();
  ui::RawImage raw_image;
  if (!presenter || !presenter->CaptureGuestOutput(raw_image)) {
    return false;
  }
  auto handle = filesystem::OpenFile(png_path, "wb");
  if (!handle) {
    return false;
  }
  auto callback = [](void* context, void* data, int size) {
    fwrite(data, 1, size, (FILE*)context);
  };
  stbi_write_png_to_func(callback, handle, static_cast<int>(raw_image.width),
                         static_cast<int>(raw_image.height), 4,
                         raw_image.data.data(),
                         static_cast<int>(raw_image.stride));
  fclose(handle);
  return true;
}

void TraceDump::AwaitGuestMemoryWrites(uint32_t base, uint32_t size) {
  // Playback waits for command translation but not for the GPU so resolves
  // can still be queued.
  CommandProcessor* command_processor = graphics_system_->command_processor();
  bool completed = false;
  threading::Fence fence;
  command_processor->CallInThread([&]() {
    completed = command_processor->AwaitGuestMemoryWrites(base, size);
    fence.Signal();
  });
  fence.Wait();
  if (!completed) {
    XELOGE("Trace dump: GPU work did not complete before the memory readback");
  }
}

// CPU time the calling thread has used.
static uint64_t GetThreadCpuTimeNs() {
#if XE_PLATFORM_WIN32
  // Advances in scheduler ticks, so only the mean of many replays is usable.
  FILETIME creation_time, exit_time, kernel_time, user_time;
  GetThreadTimes(GetCurrentThread(), &creation_time, &exit_time, &kernel_time,
                 &user_time);
  auto to_ns = [](const FILETIME& time) {
    return ((uint64_t(time.dwHighDateTime) << 32) | time.dwLowDateTime) * 100;
  };
  return to_ns(kernel_time) + to_ns(user_time);
#else
  timespec time;
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &time);
  return uint64_t(time.tv_sec) * 1000000000 + uint64_t(time.tv_nsec);
#endif  // XE_PLATFORM_WIN32
}

bool TraceDump::Benchmark(uint32_t replay_count) {
  std::filesystem::path csv_path = base_output_path_;
  csv_path.replace_filename(csv_path.stem().concat("_benchmark.csv"));
  FILE* csv = filesystem::OpenFile(csv_path, "wb");
  if (!csv) {
    XELOGE("TraceDump: could not write the benchmark results");
    return false;
  }
  std::fputs(
      "gpu_ns,cpu_ns,submissions,untimed_submissions,render_passes,"
      "pipelines\n",
      csv);

  CommandProcessor* command_processor = graphics_system_->command_processor();
  // Taken with the GPU idle. The wait for that isn't part of the CPU time.
  struct Sample {
    CommandProcessor::HostGpuTotals gpu;
    uint64_t cpu_ns_before_wait;
    uint64_t cpu_ns_after_wait;
  };
  auto take_sample = [&](Sample& sample) {
    bool timed = false;
    threading::Fence fence;
    command_processor->CallInThread([&]() {
      sample.cpu_ns_before_wait = GetThreadCpuTimeNs();
      timed = command_processor->AwaitHostGpuTotals(sample.gpu);
      sample.cpu_ns_after_wait = GetThreadCpuTimeNs();
      fence.Signal();
    });
    fence.Wait();
    return timed;
  };

  XELOGI("TraceDump: benchmarking {} replays", replay_count);
  Sample start;
  bool timed = take_sample(start);
  for (uint32_t i = 0; timed && i < replay_count; ++i) {
    for (int frame = 0; frame < player_->frame_count(); ++frame) {
      int last_command =
          static_cast<int>(player_->frame(frame)->commands.size()) - 1;
      if (last_command < 0) {
        continue;
      }
      // Unlike seeking, keeps the caches.
      player_->PlayFramePrefix(frame, last_command);
      player_->WaitOnPlayback();
    }
    Sample end;
    timed = take_sample(end);
    if (timed) {
      std::string row = fmt::format(
          "{},{},{},{},{},{}\n", end.gpu.busy_ns - start.gpu.busy_ns,
          end.cpu_ns_before_wait - start.cpu_ns_after_wait,
          end.gpu.submissions - start.gpu.submissions,
          end.gpu.untimed_submissions - start.gpu.untimed_submissions,
          end.gpu.render_passes - start.gpu.render_passes, end.gpu.pipelines);
      std::fputs(row.c_str(), csv);
      start = end;
    }
  }
  std::fclose(csv);
  if (!timed) {
    XELOGE("TraceDump: the GPU work could not be timed");
  }
  return timed;
}

int TraceDump::Run() {
  int capture_frame = cvars::trace_dump_capture_frame;
  if (capture_frame < 0) {
    BeginHostCapture();
  }
  // State accumulates across frames, so every frame has to run in order.
  int frame_count = player_->frame_count();
  XELOGI("TraceDump: replaying {} frames", frame_count);
  for (int i = 0; i < frame_count; ++i) {
    // Seeking an empty frame starts no playback, so the wait never ends.
    int last_command = static_cast<int>(player_->frame(i)->commands.size()) - 1;
    if (last_command < 0) {
      continue;
    }
    XELOGI("TraceDump: frame {}/{} ({} commands)", i, frame_count,
           last_command + 1);
    if (i == capture_frame) {
      BeginHostCapture();
    }
    if (i == cvars::trace_dump_trace_frame) {
      graphics_system_->RequestFrameTrace();
    }
    bool stop_early = i == cvars::trace_dump_edram_frame &&
                      cvars::trace_dump_stop_command >= 0 &&
                      cvars::trace_dump_stop_command < last_command;
    if (stop_early) {
      player_->PlayFramePrefix(i, cvars::trace_dump_stop_command);
    } else {
      player_->SeekFrame(i);
      player_->SeekCommand(last_command);
    }
    player_->WaitOnPlayback();
    if (i == cvars::trace_dump_edram_frame) {
      std::filesystem::path edram_path = base_output_path_;
      edram_path.replace_filename(edram_path.stem().concat("_edram.bin"));
      // The dump submits GPU work, so it has to run on the GPU thread.
      CommandProcessor* command_processor =
          graphics_system_->command_processor();
      bool edram_written = false;
      threading::Fence edram_fence;
      command_processor->CallInThread([&]() {
        edram_written = command_processor->DumpEdramSnapshotToFile(edram_path);
        edram_fence.Signal();
      });
      edram_fence.Wait();
      if (edram_written) {
        XELOGI("TraceDump: wrote the EDRAM snapshot after frame {} command {}",
               i, stop_early ? cvars::trace_dump_stop_command : last_command);
      }
    }
    if (i == capture_frame) {
      EndHostCapture();
    }
    if (i == cvars::trace_dump_memory_frame) {
      AwaitGuestMemoryWrites(cvars::trace_dump_memory_base,
                             cvars::trace_dump_memory_size);
      std::filesystem::path mem_path = base_output_path_;
      mem_path.replace_filename(mem_path.stem().concat("_mem.bin"));
      auto mem_handle = filesystem::OpenFile(mem_path, "wb");
      if (mem_handle) {
        fwrite(emulator_->memory()->physical_membase() +
                   cvars::trace_dump_memory_base,
               1, cvars::trace_dump_memory_size, mem_handle);
        fclose(mem_handle);
        XELOGI("TraceDump: wrote guest memory at frame {}", i);
      }
    }
    if (cvars::trace_dump_interval && i >= int(cvars::trace_dump_from) &&
        (!cvars::trace_dump_to || i <= int(cvars::trace_dump_to)) &&
        !((i - int(cvars::trace_dump_from)) %
          int(cvars::trace_dump_interval))) {
      std::filesystem::path frame_path = base_output_path_;
      char suffix[32];
      std::snprintf(suffix, sizeof(suffix), "_f%05d.png", i);
      frame_path.replace_filename(frame_path.stem().concat(suffix));
      CaptureToPng(frame_path);
      if (cvars::trace_dump_memory_series) {
        AwaitGuestMemoryWrites(cvars::trace_dump_memory_base,
                               cvars::trace_dump_memory_size);
        std::filesystem::path mem_path = base_output_path_;
        char mem_suffix[40];
        std::snprintf(mem_suffix, sizeof(mem_suffix), "_f%05d_mem.bin", i);
        mem_path.replace_filename(mem_path.stem().concat(mem_suffix));
        auto h = filesystem::OpenFile(mem_path, "wb");
        if (h) {
          fwrite(emulator_->memory()->physical_membase() +
                     cvars::trace_dump_memory_base,
                 1, cvars::trace_dump_memory_size, h);
          fclose(h);
        }
      }
    }
  }
  if (capture_frame < 0) {
    EndHostCapture();
  }

  bool benchmarked =
      !cvars::trace_dump_benchmark || Benchmark(cvars::trace_dump_benchmark);

  // Capture.
  int result =
      CaptureToPng(base_output_path_.replace_extension(".png")) && benchmarked
          ? 0
          : 1;

  player_.reset();
  emulator_.reset();
  return result;
}

}  //  namespace gpu
}  //  namespace xe
