// XE_NO_MSL
/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

// Writes the upload staging image directly, Vulkan only.
#define XE_TEXTURE_LOAD_DEST_IMAGE

#define XE_TEXTURE_LOAD_RESOLUTION_SCALED
#define XE_TEXTURE_LOAD_32BPB_TRANSFORM(blocks) (blocks)
#include "texture_load_32bpb.xesli"
