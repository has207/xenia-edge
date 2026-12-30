/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/util/camera_requests.h"

#include <future>

#include "third_party/catch/include/catch.hpp"

namespace xe::kernel::test {

using util::CameraMode;
using util::CameraRequests;

constexpr CameraMode kMode = {320, 240, 333333};
constexpr CameraMode kOtherMode = {640, 480, 333333};

static bool HasFrame() { return true; }
static bool HasNoFrame() { return false; }

TEST_CASE("A capture mode finishes once the camera is open",
          "[camera_requests]") {
  CameraRequests requests;
  requests.SetMode(kMode, 0x1000, 0xA);
  CHECK_FALSE(requests.Next(HasFrame));

  const auto target = requests.target();
  REQUIRE(target.mode);
  CHECK(target.mode->width == kMode.width);
  requests.FinishMode(target.generation, X_ERROR_SUCCESS);

  const auto completion = requests.Next(HasFrame);
  REQUIRE(completion);
  CHECK(completion->routine_ptr == 0x1000);
  CHECK(completion->context == 0xA);
  CHECK(completion->result == X_ERROR_SUCCESS);
  CHECK(completion->buffer_ptr == 0);
  requests.Finished();
  CHECK_FALSE(requests.Next(HasFrame));
}

TEST_CASE("Reads finish in order, each with its own frame",
          "[camera_requests]") {
  CameraRequests requests;
  requests.SetMode(kMode, 0, 0);
  requests.FinishMode(requests.target().generation, X_ERROR_SUCCESS);
  REQUIRE(requests.QueueRead({0x2000, 1, 0x40000, 640}));
  REQUIRE(requests.QueueRead({0x2000, 2, 0x80000, 640}));

  int frames = 1;
  const auto take_frame = [&frames]() { return frames-- > 0; };
  const auto first = requests.Next(take_frame);
  REQUIRE(first);
  CHECK(first->context == 1);
  CHECK(first->buffer_ptr == 0x40000);
  CHECK(first->result == X_ERROR_SUCCESS);
  requests.Finished();
  CHECK_FALSE(requests.Next(take_frame));

  const auto second = requests.Next(HasFrame);
  REQUIRE(second);
  CHECK(second->context == 2);
}

TEST_CASE("Reads don't take frames of the mode before", "[camera_requests]") {
  CameraRequests requests;
  requests.SetMode(kMode, 0, 0);
  requests.FinishMode(requests.target().generation, X_ERROR_SUCCESS);
  requests.SetMode(kOtherMode, 0, 0);
  REQUIRE(requests.QueueRead({0x2000, 1, 0x40000, 0}));

  bool took_frame = false;
  CHECK_FALSE(requests.Next([&took_frame]() { return took_frame = true; }));
  CHECK_FALSE(took_frame);
}

TEST_CASE("Another frame size cancels the reads", "[camera_requests]") {
  CameraRequests requests;
  REQUIRE(requests.SetMode(kMode, 0, 0) == X_ERROR_IO_PENDING);
  requests.FinishMode(requests.target().generation, X_ERROR_SUCCESS);
  REQUIRE(requests.QueueRead({0x2000, 1, 0x40000, 0}));
  CHECK(requests.SetMode(kOtherMode, 0x1000, 0xB) == X_ERROR_IO_PENDING);

  auto completion = requests.Next(HasFrame);
  REQUIRE(completion);
  CHECK(completion->context == 1);
  CHECK(completion->result == X_ERROR_CANCELLED);
  CHECK(completion->buffer_ptr == 0);
  requests.Finished();
  CHECK_FALSE(requests.Next(HasFrame));

  requests.FinishMode(requests.target().generation, X_ERROR_SUCCESS);
  completion = requests.Next(HasFrame);
  REQUIRE(completion);
  CHECK(completion->context == 0xB);
  CHECK(completion->result == X_ERROR_SUCCESS);
}

TEST_CASE("Another frame interval keeps the reads", "[camera_requests]") {
  CameraRequests requests;
  requests.SetMode(kMode, 0, 0);
  requests.FinishMode(requests.target().generation, X_ERROR_SUCCESS);
  REQUIRE(requests.QueueRead({0x2000, 1, 0x40000, 0}));
  CameraMode slower = kMode;
  slower.frame_interval *= 2;
  CHECK(requests.SetMode(slower, 0, 0) == X_ERROR_IO_PENDING);
  CHECK_FALSE(requests.Next(HasFrame));

  requests.FinishMode(requests.target().generation, X_ERROR_SUCCESS);
  const auto completion = requests.Next(HasFrame);
  REQUIRE(completion);
  CHECK(completion->context == 1);
  CHECK(completion->result == X_ERROR_SUCCESS);
}

TEST_CASE("Setting the current mode again changes nothing",
          "[camera_requests]") {
  CameraRequests requests;
  requests.SetMode(kMode, 0, 0);
  const auto generation = requests.target().generation;
  requests.FinishMode(generation, X_ERROR_SUCCESS);
  REQUIRE(requests.QueueRead({0x2000, 1, 0x40000, 0}));

  CHECK(requests.SetMode(kMode, 0x1000, 0xA) == X_ERROR_SUCCESS);
  CHECK(requests.target().generation == generation);
  CHECK_FALSE(requests.Next(HasNoFrame));
  const auto completion = requests.Next(HasFrame);
  REQUIRE(completion);
  CHECK(completion->context == 1);
  requests.Finished();

  requests.Stop();
  CHECK(requests.SetMode(kMode, 0x1000, 0xA) == X_ERROR_IO_PENDING);
}

TEST_CASE("One mode change at a time", "[camera_requests]") {
  CameraRequests requests;
  requests.SetMode(kMode, 0x1000, 0xA);
  const auto target = requests.target();
  CHECK(requests.SetMode(kOtherMode, 0x1000, 0xB) == X_ERROR_BUSY);
  CHECK(requests.SetMode(kMode, 0x1000, 0xC) == X_ERROR_BUSY);

  requests.FinishMode(target.generation, X_ERROR_SUCCESS);
  const auto completion = requests.Next(HasNoFrame);
  REQUIRE(completion);
  CHECK(completion->context == 0xA);
  requests.Finished();
  CHECK_FALSE(requests.Next(HasNoFrame));
}

TEST_CASE("Stopping cancels what's pending", "[camera_requests]") {
  CameraRequests requests;
  requests.SetMode(kMode, 0x1000, 0xA);
  const auto stopped = requests.target();
  REQUIRE(requests.QueueRead({0x2000, 1, 0x40000, 0}));
  requests.Stop();
  for (const uint32_t context : {0xAu, 1u}) {
    const auto completion = requests.Next(HasFrame);
    REQUIRE(completion);
    CHECK(completion->context == context);
    CHECK(completion->result == X_ERROR_CANCELLED);
    requests.Finished();
  }

  // The camera opening for the stopped mode says nothing about this one.
  requests.SetMode(kOtherMode, 0x1000, 0xB);
  requests.FinishMode(stopped.generation, X_ERROR_SUCCESS);
  CHECK_FALSE(requests.Next(HasFrame));
}

TEST_CASE("Reads go on once an unplugged camera is back", "[camera_requests]") {
  CameraRequests requests;
  requests.SetMode(kMode, 0, 0);
  const auto plugged_in = requests.target();
  requests.FinishMode(plugged_in.generation, X_ERROR_SUCCESS);
  REQUIRE(requests.QueueRead({0x2000, 1, 0x40000, 0}));
  requests.Unplug();
  auto completion = requests.Next(HasFrame);
  REQUIRE(completion);
  CHECK(completion->context == 1);
  CHECK(completion->result == X_ERROR_CANCELLED);
  requests.Finished();

  const auto target = requests.target();
  CHECK(target.generation != plugged_in.generation);
  REQUIRE(target.mode);
  CHECK(*target.mode == kMode);
  CHECK(requests.SetMode(kMode, 0x1000, 0xA) == X_ERROR_SUCCESS);
  REQUIRE(requests.QueueRead({0x2000, 2, 0x40000, 0}));
  CHECK_FALSE(requests.Next(HasFrame));
  requests.FinishMode(target.generation, X_ERROR_SUCCESS);
  completion = requests.Next(HasFrame);
  REQUIRE(completion);
  CHECK(completion->context == 2);
  CHECK(completion->result == X_ERROR_SUCCESS);
}

TEST_CASE("The mode is kept if the camera can't open again",
          "[camera_requests]") {
  CameraRequests requests;
  requests.SetMode(kMode, 0, 0);
  requests.FinishMode(requests.target().generation, X_ERROR_SUCCESS);
  requests.Unplug();
  requests.FinishMode(requests.target().generation,
                      X_ERROR_DEVICE_NOT_CONNECTED);
  requests.Unplug();
  CHECK(requests.target().mode == kMode);
}

TEST_CASE("Unplugging cancels a pending mode for good", "[camera_requests]") {
  CameraRequests requests;
  requests.SetMode(kMode, 0x1000, 0xA);
  requests.Unplug();
  const auto completion = requests.Next(HasFrame);
  REQUIRE(completion);
  CHECK(completion->context == 0xA);
  CHECK(completion->result == X_ERROR_CANCELLED);
  CHECK_FALSE(requests.target().mode);
}

TEST_CASE("Other requests finish without a mode", "[camera_requests]") {
  CameraRequests requests;
  requests.Finish(0x3000, 0xD);
  const auto completion = requests.Next(HasNoFrame);
  REQUIRE(completion);
  CHECK(completion->routine_ptr == 0x3000);
  CHECK(completion->context == 0xD);
  CHECK(completion->result == X_ERROR_SUCCESS);
}

TEST_CASE("A camera that can't open fails its mode", "[camera_requests]") {
  CameraRequests requests;
  requests.SetMode(kMode, 0x1000, 0xA);
  REQUIRE(requests.QueueRead({0x2000, 1, 0x40000, 0}));
  requests.FinishMode(requests.target().generation,
                      X_ERROR_DEVICE_NOT_CONNECTED);
  CHECK_FALSE(requests.target().mode);
  auto completion = requests.Next(HasNoFrame);
  REQUIRE(completion);
  CHECK(completion->context == 0xA);
  CHECK(completion->result == X_ERROR_DEVICE_NOT_CONNECTED);
  completion = requests.Next(HasNoFrame);
  REQUIRE(completion);
  CHECK(completion->context == 1);
  CHECK(completion->result == X_ERROR_CANCELLED);
}

TEST_CASE("Only so many reads can be queued", "[camera_requests]") {
  CameraRequests requests;
  uint32_t queued = 0;
  while (queued < 100 && requests.QueueRead({0x2000, queued, 0x40000, 0})) {
    ++queued;
  }
  CHECK(queued == CameraRequests::kMaxReads);
  requests.Stop();
  CHECK(requests.QueueRead({0x2000, 0, 0x40000, 0}));
}

TEST_CASE("Stopping waits for the last routine to return",
          "[camera_requests]") {
  CameraRequests requests;
  REQUIRE(requests.QueueRead({0x2000, 1, 0x40000, 0}));
  requests.Stop();
  CHECK_FALSE(requests.target().mode);
  CHECK_FALSE(requests.WaitUntilIdle(std::chrono::milliseconds(1)));

  REQUIRE(requests.Next(HasNoFrame));
  // Its routine is running now.
  CHECK_FALSE(requests.WaitUntilIdle(std::chrono::milliseconds(1)));

  auto idle = std::async(std::launch::async, [&requests]() {
    return requests.WaitUntilIdle(std::chrono::seconds(10));
  });
  requests.Finished();
  CHECK(idle.get());
}

}  // namespace xe::kernel::test
