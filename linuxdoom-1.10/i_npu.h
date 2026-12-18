// Emacs style mode select   -*- C++ -*-
//-----------------------------------------------------------------------------
//
// This source is available for distribution and/or modification
// only under the terms of the DOOM Source Code License as
// published by id Software. All rights reserved.
//
// The source is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// FITNESS FOR A PARTICULAR PURPOSE. See the DOOM Source Code License
// for more details.
//
// DESCRIPTION:
//	Optional real-time neural super-resolution on the Qualcomm Hexagon NPU
//	via dynamically loaded ONNX Runtime + QNN Execution Provider (HTP).
//	Plain C interface so DOOM headers and Win32/ORT headers never collide.
//
//-----------------------------------------------------------------------------

#ifndef __I_NPU__
#define __I_NPU__

// Initializes ONNX Runtime + QNN HTP session for an in_w x in_h RGBA8 frame.
// model_path: path to a quantized INT8/UINT8 super-resolution .onnx model.
// ort_dir:    optional directory containing onnxruntime.dll and QnnHtp.dll
//             (NULL to search beside the executable / standard DLL search path).
// preserve_hud: if non-zero, keep DOOM's bottom 32-row status bar crisp with
//               nearest-neighbor scaling when hud_active is passed to NPU_Upscale.
// log_stats:    if non-zero, print periodic inference latency to stdout.
// Returns 1 on success, 0 on failure (caller falls back to standard renderer).
int NPU_Init (int in_w, int in_h, const char* model_path,
	      const char* ort_dir, int preserve_hud, int log_stats);

// True while a Hexagon NPU session is active.
int NPU_Active (void);

// Reports the upscaled RGBA8 dimensions produced by NPU_Upscale.
void NPU_OutputSize (int* out_w, int* out_h);

// Upscales an in_w x in_h RGBA8 framebuffer on the Hexagon NPU.
// Returns a pointer to an internal out_w x out_h RGBA8 buffer, or NULL on error.
const unsigned char* NPU_Upscale (const unsigned char* rgba_in, int hud_active);

// Releases the ONNX Runtime session, buffers, and loaded DLL.
void NPU_Shutdown (void);

#endif
