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
//	Optional real-time neural style transfer on the Qualcomm Hexagon NPU
//	via dynamically loaded ONNX Runtime + QNN Execution Provider (HTP).
//	Plain C interface so DOOM headers and Win32/ORT headers never collide.
//
//-----------------------------------------------------------------------------

#ifndef __I_NPU_STYLE__
#define __I_NPU_STYLE__

typedef struct
{
    const char*	model_path;	// Path to quantized INT8 QDQ .onnx style model
    const char*	ort_dir;	// Optional dir containing onnxruntime.dll + QnnHtp.dll
    const char*	dump_dir;	// Optional dir to dump raw + styled frames for capture
    int		dump_max;	// Max frames to dump (0 = disabled)
    int		preserve_hud;	// Keep DOOM's bottom 32-row status bar unstyled & crisp
    float	temporal_alpha;	// Motion-adaptive EMA blend weight (0.0 = off, e.g. 0.35)
    float	strength;	// Style blend strength (0.0 = raw, 1.0 = full style)
    int		force_cpu;	// If non-zero, force Arm64 CPU EP instead of Hexagon NPU
    int		log_stats;	// If non-zero, log periodic inference latency to stdout
} npu_style_config_t;

// Initializes ONNX Runtime + QNN HTP (or CPU fallback) session for an
// in_w x in_h RGBA8 framebuffer.
// Returns 1 on success, 0 on failure (caller falls back to standard renderer).
int NPU_Style_Init (int in_w, int in_h, const npu_style_config_t* cfg);

// True while a live neural style-transfer session is active.
int NPU_Style_Active (void);

// Reports the styled RGBA8 output dimensions (e.g. 320x200 or 640x400).
void NPU_Style_OutputSize (int* out_w, int* out_h);

// Restyles an in_w x in_h RGBA8 framebuffer on the Hexagon NPU.
// Returns pointer to an internal out_w x out_h RGBA8 buffer, or NULL on error.
const unsigned char* NPU_Style_Process (const unsigned char* rgba_in,
					int hud_active);

// Releases ONNX Runtime resources, internal buffers, and loaded DLL.
void NPU_Style_Shutdown (void);

#endif
