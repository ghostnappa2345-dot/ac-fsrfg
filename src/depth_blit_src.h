#pragma once
// Generated from shaders/depth_blit.hlsl for builds without fxc (ACDB_RUNTIME_SHADER).
static const char kDepthBlitHlsl[] =
"// Depth blit for the capture slots (spec 6.5): reads the typed SRV of the\n"
"// game's depth (R32_FLOAT, R24_UNORM_X8_TYPELESS, R16_UNORM or\n"
"// R32_FLOAT_X8X24_TYPELESS; the red channel is the depth either way) and\n"
"// writes it to the slot's R32_FLOAT UAV. Both textures have the same size;\n"
"// the dispatch rounds up to 8x8 groups, so threads outside it return.\n"
"// No constant buffer and no sampler: CaptureSlots saves and restores only the\n"
"// compute shader, SRV slot 0 and UAV slot 0.\n"
"// Compiled at build time by fxc (cs_5_0) into a header; never at runtime.\n"
"Texture2D<float> src : register(t0);\n"
"RWTexture2D<float> dst : register(u0);\n"
"\n"
"[numthreads(8, 8, 1)]\n"
"void main(uint3 id : SV_DispatchThreadID) {\n"
"    uint w, h;\n"
"    dst.GetDimensions(w, h);\n"
"    if (id.x >= w || id.y >= h) return;\n"
"    dst[id.xy] = src.Load(int3(id.xy, 0));\n"
"}\n";
