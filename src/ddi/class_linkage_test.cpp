// Copyright (c) 2026 D-Ogi
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// PROVENANCE: DXVK fork D-Ogi/dxvk, MIT.
//
// Host test of the shader model 5.0 class linkage data of the D3D11 layer: the
// packed interface slot data the shader reads, the binding mask of a shader
// that indexes its bindings through an interface, and the state of the
// interface slots of one stage. No GPU and no device: every check below is a
// function of its arguments.
//
// Prints "PASSED: 0 failure(s)" or "FAILED: <n> failure(s)" and returns 0 or 1.

#include <cstdio>

#include <dxbc/dxbc_interface.h>

#include "../d3d11/d3d11_class_linkage.h"
#include "../d3d11/d3d11_context_state.h"

using namespace dxvk;

namespace dxvk {

  // Each DLL of this tree defines the logger instance; so does this program. The
  // second argument keeps it from writing a file unless a log path is set, as the
  // engine DLL does.
  Logger Logger::s_instance("class_linkage_test.log", true);

}

static int g_failures = 0;

static void Check(bool ok, const char* what) {
  std::printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) g_failures++;
}

int main() {
  // The shader reads the interface slot data as a uint4 whose fields sit where
  // dxbc_spv::dxbc::InstanceData puts them: the constant buffer index at bit 0,
  // the sampler at bit 4, the shader resource at bit 8 and the constant buffer
  // offset at bit 16 (dxbc_registers.cpp, buildThisFunction). D3D11DDIARG_POINTERDATA
  // packs the same four values in another order and with other widths, so the
  // conversion names each field and copies none of the bits.
  D3D11PointerData pointerData = { };
  pointerData.cbId        = 3u;
  pointerData.cbOffset    = 0x1234u;
  pointerData.baseTexture = 0x5au;
  pointerData.baseSampler = 7u;

  D3D11InstanceData encoded = EncodeInstanceData(11u, pointerData);

  dxbc_spv::dxbc::InstanceData expected(3u, 0x1234u, 0x5au, 7u, 11u);

  Check(encoded.data == expected.data, "the packed slot data is the dxbc-spirv one");
  Check(encoded.functionTable == 11u, "the function table identifier passes through");
  Check(((encoded.data >> 0u) & 0xfu) == 3u, "the constant buffer index sits at bit 0");
  Check(((encoded.data >> 4u) & 0xfu) == 7u, "the sampler index sits at bit 4");
  Check(((encoded.data >> 8u) & 0xffu) == 0x5au, "the shader resource index sits at bit 8");
  Check(((encoded.data >> 16u) & 0xffffu) == 0x1234u, "the constant buffer offset sits at bit 16");

  D3D11InstanceData unassigned = { };
  Check(unassigned.functionTable == dxbc_spv::dxbc::InstanceData::DefaultFunctionTable,
    "an unassigned slot carries the default function table");

  // A shader that declares an interface indexes its constant buffers, shader
  // resources and samplers at run time and declares none of them. Its binding
  // mask therefore covers the whole shader model 5.0 range of the stage: a mask
  // built from the declarations alone is empty, and the context then binds none
  // of the resources the application set (the shader reads defaults instead).
  D3D11BindingMask mask = { };
  Check(mask.empty(), "a mask of a shader without declarations starts empty");

  SetInterfaceBindingMask(mask);

  Check(!mask.empty(), "the interface mask is not empty");

  bool allCbvs = true;
  for (uint32_t i = 0u; i < D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT; i++)
    allCbvs &= bool(mask.cbvMask & (1u << i));
  Check(allCbvs, "every constant buffer slot of the stage is marked");

  bool allSamplers = true;
  for (uint32_t i = 0u; i < D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT; i++)
    allSamplers &= bool(mask.samplerMask & (1u << i));
  Check(allSamplers, "every sampler slot of the stage is marked");

  bool allSrvs = true;
  for (uint32_t i = 0u; i < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT; i++)
    allSrvs &= bool(mask.srvMask[i / 64u] & (uint64_t(1u) << (i % 64u)));
  Check(allSrvs, "every shader resource slot of the stage is marked");

  Check(!mask.uavMask, "unordered access views stay out of the interface mask");

  // The interface slots of one stage. The count is the number of assigned slots
  // and it governs what the next assignment and ClearState release: a count
  // that stays zero leaves stale references behind and clears nothing.
  D3D11ClassInstanceState state;
  Check(!state.instanceCount, "a new state has no assigned slots");

  state.instanceCount = 4u;
  state.data[0u] = encoded;
  state.data[D3D11ClassInstanceState::MaxInstances - 1u] = encoded;
  state.reset();

  Check(!state.instanceCount, "reset releases the slot count");
  Check(!state.data[0u].data
     && state.data[0u].functionTable == D3D11InstanceData::DefaultFunctionTable,
    "reset returns the first slot to the unassigned data");
  Check(!state.data[D3D11ClassInstanceState::MaxInstances - 1u].data,
    "reset clears the data of the last slot, which no count covers");

  std::printf("%s: %d failure(s)\n", g_failures ? "FAILED" : "PASSED", g_failures);
  return g_failures ? 1 : 0;
}
