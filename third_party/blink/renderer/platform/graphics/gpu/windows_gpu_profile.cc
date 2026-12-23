// Copyright 2026 The browser Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "third_party/blink/renderer/platform/graphics/gpu/windows_gpu_profile.h"

#include <GLES3/gl3.h>

#include "third_party/blink/public/common/user_agent/presents_macos_platform.h"
#include "third_party/blink/public/common/user_agent/presents_windows_platform.h"

namespace blink {

namespace {

struct IntValue {
  uint32_t pname;
  int64_t value;
};

// ANGLE's Direct3D 11 backend on Windows (feature level 11_1), as measured;
// the vertex uniform values are a non-NVIDIA GPU's.
constexpr IntValue kIntValues[] = {
    {GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, 32},
    {GL_MAX_FRAGMENT_UNIFORM_VECTORS, 1024},
    {GL_MAX_RENDERBUFFER_SIZE, 16384},
    {GL_MAX_TEXTURE_IMAGE_UNITS, 16},
    {GL_MAX_TEXTURE_SIZE, 16384},
    {GL_MAX_VARYING_VECTORS, 30},
    {GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS, 16},
    {GL_MAX_VERTEX_UNIFORM_VECTORS, kWindowsGpuVertexUniformVectors},
    {GL_MAX_COMBINED_FRAGMENT_UNIFORM_COMPONENTS, 200704},
    {GL_MAX_COMBINED_UNIFORM_BLOCKS, 24},
    {GL_MAX_COMBINED_VERTEX_UNIFORM_COMPONENTS, 212992},
    {GL_MAX_ELEMENT_INDEX, 4294967294},
    {GL_MAX_FRAGMENT_INPUT_COMPONENTS, 120},
    {GL_MAX_FRAGMENT_UNIFORM_BLOCKS, 12},
    {GL_MAX_FRAGMENT_UNIFORM_COMPONENTS, 4096},
    {GL_MAX_SAMPLES, 8},
    {GL_MAX_TRANSFORM_FEEDBACK_INTERLEAVED_COMPONENTS, 120},
    {GL_MAX_UNIFORM_BUFFER_BINDINGS, 24},
    {GL_MAX_VARYING_COMPONENTS, 120},
    {GL_MAX_VERTEX_OUTPUT_COMPONENTS, 120},
    {GL_MAX_VERTEX_UNIFORM_BLOCKS, 12},
    {GL_MAX_VERTEX_UNIFORM_COMPONENTS, kWindowsGpuVertexUniformVectors * 4},
};

constexpr std::string_view kWebgpuFeatures[] = {
    "atomic-vec2u-min-max",
    "bgra8unorm-storage",
    "clip-distances",
    "core-features-and-limits",
    "depth-clip-control",
    "depth32float-stencil8",
    "dual-source-blending",
    "float32-blendable",
    "float32-filterable",
    "indirect-first-instance",
    "primitive-index",
    "rg11b10ufloat-renderable",
    "shader-f16",
    "subgroup-size-control",
    "subgroups",
    "texture-component-swizzle",
    "texture-compression-bc",
    "texture-compression-bc-sliced-3d",
    "texture-compression-unaligned",
    "texture-formats-tier1",
    "texture-formats-tier2",
    "timestamp-query",
};

constexpr IntValue kMacosIntValues[] = {
    {GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, 32},
    {GL_MAX_FRAGMENT_UNIFORM_VECTORS, 1024},
    {GL_MAX_RENDERBUFFER_SIZE, 16384},
    {GL_MAX_TEXTURE_IMAGE_UNITS, 16},
    {GL_MAX_TEXTURE_SIZE, 16384},
    {GL_MAX_VARYING_VECTORS, 31},
    {GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS, 16},
    {GL_MAX_VERTEX_UNIFORM_VECTORS, 1024},
    {GL_MAX_COMBINED_FRAGMENT_UNIFORM_COMPONENTS, 200704},
    {GL_MAX_COMBINED_UNIFORM_BLOCKS, 24},
    {GL_MAX_COMBINED_VERTEX_UNIFORM_COMPONENTS, 200704},
    {GL_MAX_ELEMENT_INDEX, 4294967294},
    {GL_MAX_FRAGMENT_INPUT_COMPONENTS, 124},
    {GL_MAX_FRAGMENT_UNIFORM_BLOCKS, 12},
    {GL_MAX_FRAGMENT_UNIFORM_COMPONENTS, 4096},
    {GL_MAX_SAMPLES, 4},
    {GL_MAX_TRANSFORM_FEEDBACK_INTERLEAVED_COMPONENTS, 64},
    {GL_MAX_UNIFORM_BUFFER_BINDINGS, 24},
    {GL_MAX_VARYING_COMPONENTS, 124},
    {GL_MAX_VERTEX_OUTPUT_COMPONENTS, 124},
    {GL_MAX_VERTEX_UNIFORM_BLOCKS, 12},
    {GL_MAX_VERTEX_UNIFORM_COMPONENTS, 4096},
};

constexpr std::string_view kHiddenExtensions[] = {
    "WEBGL_compressed_texture_astc",
    "WEBGL_compressed_texture_etc",
    "WEBGL_compressed_texture_etc1",
};

}  // namespace

bool PresentsWindowsGpu() {
  return PresentsWindowsPlatform();
}

bool PresentsMacosGpu() {
  return PresentsMacosPlatform();
}

std::optional<int64_t> WindowsGpuIntParameter(uint32_t pname) {
  if (PresentsMacosGpu()) {
    for (const IntValue& entry : kMacosIntValues) {
      if (entry.pname == pname) {
        return entry.value;
      }
    }
    return std::nullopt;
  }
  if (!PresentsWindowsGpu()) {
    return std::nullopt;
  }
  for (const IntValue& entry : kIntValues) {
    if (entry.pname == pname) {
      return entry.value;
    }
  }
  return std::nullopt;
}

std::optional<float> WindowsGpuFloatParameter(uint32_t pname) {
  if ((!PresentsWindowsGpu() && !PresentsMacosGpu()) ||
      pname != GL_MAX_TEXTURE_LOD_BIAS) {
    return std::nullopt;
  }
  return 2.0f;
}

std::optional<std::array<int32_t, 2>> WindowsGpuIntPairParameter(
    uint32_t pname) {
  if (pname != GL_MAX_VIEWPORT_DIMS) {
    return std::nullopt;
  }
  if (PresentsMacosGpu()) {
    return std::array<int32_t, 2>{16384, 16384};
  }
  if (!PresentsWindowsGpu()) {
    return std::nullopt;
  }
  return std::array<int32_t, 2>{32767, 32767};
}

std::optional<std::array<float, 2>> WindowsGpuFloatPairParameter(
    uint32_t pname) {
  if (pname != GL_ALIASED_POINT_SIZE_RANGE) {
    return std::nullopt;
  }
  if (PresentsMacosGpu()) {
    return std::array<float, 2>{1.0f, 511.0f};
  }
  if (!PresentsWindowsGpu()) {
    return std::nullopt;
  }
  return std::array<float, 2>{1.0f, 1024.0f};
}

bool WindowsGpuPrecisionFormat(uint32_t precision_type,
                               std::array<int32_t, 2>& range,
                               int32_t& precision) {
  if (!PresentsWindowsGpu() && !PresentsMacosGpu()) {
    return false;
  }
  switch (precision_type) {
    case GL_LOW_FLOAT:
    case GL_MEDIUM_FLOAT:
    case GL_HIGH_FLOAT:
      range = {127, 127};
      precision = 23;
      return true;
    case GL_LOW_INT:
    case GL_MEDIUM_INT:
    case GL_HIGH_INT:
      range = {31, 30};
      precision = 0;
      return true;
    default:
      return false;
  }
}

bool WindowsGpuHidesExtension(std::string_view name) {
  if (!PresentsWindowsGpu() && !PresentsMacosGpu()) {
    return false;
  }
  for (std::string_view hidden : kHiddenExtensions) {
    if (hidden == name) {
      return true;
    }
  }
  return false;
}

int64_t WindowsGpuCombinedVertexUniformComponents(int vertex_uniform_vectors) {
  return int64_t{12} * 16384 + int64_t{4} * vertex_uniform_vectors;
}

std::optional<std::array<uint32_t, 2>> WindowsGpuSubgroupRange(
    std::string_view vendor,
    std::string_view architecture) {
  if (vendor == "nvidia") {
    return std::array<uint32_t, 2>{32, 32};
  }
  if (vendor == "amd") {
    if (architecture.starts_with("gcn-")) {
      return std::array<uint32_t, 2>{64, 64};
    }
    if (architecture.starts_with("rdna-")) {
      return std::array<uint32_t, 2>{32, 64};
    }
    return std::nullopt;
  }
  if (vendor == "intel") {
    // Capability reports of each generation on its newest driver: Gen 12 LP
    // runs 16 wide (Dawn lowers the minimum to 8); Gen 12 HP and Xe LPG 8 to
    // 32; Gen 9 and Gen 11 16 only; Gen 8 none read (shader model 5.1,
    // inferred).
    if (architecture == "gen-12lp") {
      return std::array<uint32_t, 2>{8, 16};
    }
    if (architecture == "gen-12hp" || architecture == "xe-lpg") {
      return std::array<uint32_t, 2>{8, 32};
    }
    if (architecture == "gen-9" || architecture == "gen-11") {
      return std::array<uint32_t, 2>{16, 16};
    }
    if (architecture == "gen-8") {
      return std::array<uint32_t, 2>{0, 0};
    }
    if (architecture.starts_with("gen-") || architecture.starts_with("xe-")) {
      return std::array<uint32_t, 2>{16, 32};
    }
  }
  return std::nullopt;
}

base::span<const std::string_view> WindowsGpuWebgpuFeatures() {
  return kWebgpuFeatures;
}

void ApplyWindowsGpuWebgpuLimits(wgpu::Limits& limits,
                                 wgpu::CompatibilityModeLimits& compat_limits) {
  limits.maxTextureDimension1D = 16384;
  limits.maxTextureDimension2D = 16384;
  limits.maxTextureDimension3D = 2048;
  limits.maxTextureArrayLayers = 2048;
  limits.maxBindGroups = 4;
  limits.maxBindGroupsPlusVertexBuffers = 24;
  limits.maxBindingsPerBindGroup = 1000;
  limits.maxDynamicUniformBuffersPerPipelineLayout = 10;
  limits.maxDynamicStorageBuffersPerPipelineLayout = 8;
  limits.maxSampledTexturesPerShaderStage = 48;
  limits.maxSamplersPerShaderStage = 16;
  limits.maxStorageBuffersPerShaderStage = 16;
  limits.maxStorageTexturesPerShaderStage = 8;
  limits.maxUniformBuffersPerShaderStage = 12;
  limits.maxUniformBufferBindingSize = 65536;
  limits.maxStorageBufferBindingSize = 2147483644;
  limits.minUniformBufferOffsetAlignment = 256;
  limits.minStorageBufferOffsetAlignment = 256;
  limits.maxVertexBuffers = 8;
  limits.maxBufferSize = 2147483648;
  limits.maxVertexAttributes = 30;
  limits.maxVertexBufferArrayStride = 2048;
  limits.maxInterStageShaderVariables = 28;
  limits.maxColorAttachments = 8;
  limits.maxColorAttachmentBytesPerSample = 128;
  limits.maxComputeWorkgroupStorageSize = 32768;
  limits.maxComputeInvocationsPerWorkgroup = 1024;
  limits.maxComputeWorkgroupSizeX = 1024;
  limits.maxComputeWorkgroupSizeY = 1024;
  limits.maxComputeWorkgroupSizeZ = 64;
  limits.maxComputeWorkgroupsPerDimension = 65535;
  limits.maxImmediateSize = 64;
  compat_limits.maxStorageBuffersInFragmentStage = 16;
  compat_limits.maxStorageTexturesInFragmentStage = 8;
  compat_limits.maxStorageBuffersInVertexStage = 16;
  compat_limits.maxStorageTexturesInVertexStage = 8;
}

}  // namespace blink
