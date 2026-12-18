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
//	Real-time neural style transfer on the Qualcomm Hexagon NPU using
//	ONNX Runtime's C API with the QNN Execution Provider (HTP backend).
//
//	ONNX Runtime is loaded dynamically at runtime via LoadLibraryA /
//	GetProcAddress("OrtGetApiBase") so raylib_DOOM has zero link-time
//	dependency on onnxruntime.lib and falls back cleanly when the NPU
//	runtime or model is absent.
//
//	Includes:
//	  - Arbitrary model output resolution (e.g. 320x200 or 640x400 CRT)
//	  - Motion-adaptive EMA temporal stabilization (-npu-temporal)
//	  - Crisp status bar preservation (-npu-preserve-hud)
//	  - Style strength blending (-npu-strength)
//	  - Automatic fallback when NPU/QNN EP is unavailable
//
//-----------------------------------------------------------------------------

#include "i_npu_style.h"

#ifdef _WIN32

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wmacro-redefined"
#endif
#include "onnxruntime_c_api.h"
#ifdef __clang__
#pragma clang diagnostic pop
#endif

typedef const OrtApiBase* (ORT_API_CALL *OrtGetApiBaseFn)(void);

// Status bar height in DOOM's native 320x200 framebuffer (st_stuff.h: ST_HEIGHT).
#define DOOM_HUD_ROWS 32

static HMODULE			g_ort_dll;
static const OrtApi*		g_ort;
static OrtEnv*			g_env;
static OrtSessionOptions*	g_opts;
static OrtSession*		g_session;
static OrtMemoryInfo*		g_mem_info;
static OrtValue*		g_in_tensor;
static OrtValue*		g_out_tensor;
static char*			g_in_name;
static char*			g_out_name;
static OrtAllocator*		g_alloc;

static int			g_active;
static int			g_using_npu;
static int			g_in_w;
static int			g_in_h;
static int			g_out_w;
static int			g_out_h;
static int			g_preserve_hud;
static float			g_temporal_alpha;
static float			g_strength;
static int			g_log_stats;

static char			g_dump_dir[512];
static int			g_dump_max;
static int			g_dump_count;
static int			g_frame_idx;

static float*			g_in_nchw;
static float*			g_out_nchw;
static unsigned char*		g_out_rgba;
static unsigned char*		g_prev_in_rgba;
static unsigned char*		g_prev_out_rgba;
static int			g_has_prev;

static LARGE_INTEGER		g_qpc_freq;
static double			g_stat_infer_sum;
static double			g_stat_total_sum;
static double			g_stat_min;
static double			g_stat_max;
static int			g_stat_frames;

static double NPU_NowMs (void)
{
    LARGE_INTEGER t;
    QueryPerformanceCounter (&t);
    return (double)t.QuadPart * 1000.0 / (double)g_qpc_freq.QuadPart;
}

static int NPU_Check (OrtStatus* st, const char* what)
{
    if (st)
    {
	const char* msg = g_ort->GetErrorMessage (st);
	fprintf (stderr, "NPU-Style: %s failed: %s\n", what, msg ? msg : "(unknown)");
	g_ort->ReleaseStatus (st);
	return 0;
    }
    return 1;
}

static inline unsigned char ClampU8 (float v)
{
    if (v <= 0.0f) return 0;
    if (v >= 255.0f) return 255;
    return (unsigned char)(v + 0.5f);
}

// Pack RGBA8 [H, W, 4] -> planar float32 NCHW [1, 3, H, W] in [0, 255].
static void RGBA_To_NCHW_F32 (const unsigned char* rgba, int w, int h, float* dst)
{
    size_t plane = (size_t)w * (size_t)h;
    float* dst_r = dst;
    float* dst_g = dst + plane;
    float* dst_b = dst + plane * 2;
    size_t i;

    for (i = 0; i < plane; i++)
    {
	dst_r[i] = (float)rgba[i * 4 + 0];
	dst_g[i] = (float)rgba[i * 4 + 1];
	dst_b[i] = (float)rgba[i * 4 + 2];
    }
}

// Unpack planar float32 NCHW [1, 3, out_h, out_w] -> RGBA8 [out_h, out_w, 4].
// Applies optional style strength blending and motion-adaptive EMA temporal
// stabilization to suppress per-frame CNN shimmer without motion ghosting.
static void NCHW_F32_To_RGBA (const float* src,
			      const unsigned char* raw_in,
			      unsigned char* dst)
{
    size_t plane = (size_t)g_out_w * (size_t)g_out_h;
    const float* src_r = src;
    const float* src_g = src + plane;
    const float* src_b = src + plane * 2;
    int do_strength = (g_strength < 0.999f);
    int do_temporal = (g_temporal_alpha > 0.001f && g_has_prev);
    float s_style = g_strength;
    float s_orig = 1.0f - g_strength;
    int oy, ox;

    for (oy = 0; oy < g_out_h; oy++)
    {
	int iy = (oy * g_in_h) / g_out_h;
	for (ox = 0; ox < g_out_w; ox++)
	{
	    size_t oidx = (size_t)oy * (size_t)g_out_w + (size_t)ox;
	    float r = src_r[oidx];
	    float g = src_g[oidx];
	    float b = src_b[oidx];

	    if (r < 0.0f) r = 0.0f; else if (r > 255.0f) r = 255.0f;
	    if (g < 0.0f) g = 0.0f; else if (g > 255.0f) g = 255.0f;
	    if (b < 0.0f) b = 0.0f; else if (b > 255.0f) b = 255.0f;

	    int ix = (ox * g_in_w) / g_out_w;
	    size_t iidx = ((size_t)iy * (size_t)g_in_w + (size_t)ix) * 4;

	    if (do_strength)
	    {
		r = r * s_style + (float)raw_in[iidx + 0] * s_orig;
		g = g * s_style + (float)raw_in[iidx + 1] * s_orig;
		b = b * s_style + (float)raw_in[iidx + 2] * s_orig;
	    }

	    if (do_temporal)
	    {
		// Motion-adaptive EMA: measure L1 change in the raw input pixel.
		// Static regions (diff ~ 0) get full temporal_alpha smoothing;
		// fast-moving pixels (diff >= 48) drop alpha to 0 (no ghosting).
		int dr = (int)raw_in[iidx + 0] - (int)g_prev_in_rgba[iidx + 0];
		int dg = (int)raw_in[iidx + 1] - (int)g_prev_in_rgba[iidx + 1];
		int db = (int)raw_in[iidx + 2] - (int)g_prev_in_rgba[iidx + 2];
		if (dr < 0) dr = -dr;
		if (dg < 0) dg = -dg;
		if (db < 0) db = -db;
		int diff = (dr + dg + db) / 3;

		if (diff < 48)
		{
		    float motion_keep = 1.0f - ((float)diff / 48.0f);
		    float a = g_temporal_alpha * motion_keep;
		    float inv_a = 1.0f - a;
		    size_t p4 = oidx * 4;
		    r = r * inv_a + (float)g_prev_out_rgba[p4 + 0] * a;
		    g = g * inv_a + (float)g_prev_out_rgba[p4 + 1] * a;
		    b = b * inv_a + (float)g_prev_out_rgba[p4 + 2] * a;
		}
	    }

	    size_t p4 = oidx * 4;
	    dst[p4 + 0] = ClampU8 (r);
	    dst[p4 + 1] = ClampU8 (g);
	    dst[p4 + 2] = ClampU8 (b);
	    dst[p4 + 3] = 255;
	}
    }
}

// Composite DOOM's bottom 32-row status bar with crisp nearest-neighbor
// scaling so 1-pixel bitmap fonts and Doomguy's face remain razor-sharp.
static void Composite_Crisp_HUD (const unsigned char* rgba_in,
				 unsigned char* rgba_out)
{
    int hud_in_y0 = g_in_h - DOOM_HUD_ROWS;
    int hud_out_y0 = (hud_in_y0 * g_out_h) / g_in_h;
    int oy, ox;

    if (hud_in_y0 < 0)
	return;

    for (oy = hud_out_y0; oy < g_out_h; oy++)
    {
	int iy = (oy * g_in_h) / g_out_h;
	const unsigned char* src_row = rgba_in + (size_t)iy * (size_t)g_in_w * 4;
	unsigned char* dst_row = rgba_out + (size_t)oy * (size_t)g_out_w * 4;
	for (ox = 0; ox < g_out_w; ox++)
	{
	    int ix = (ox * g_in_w) / g_out_w;
	    memcpy (dst_row + (size_t)ox * 4, src_row + (size_t)ix * 4, 4);
	}
    }
}

static void Dump_Raw_RGBA (const char* path, const unsigned char* buf,
			   int w, int h)
{
    FILE* f = fopen (path, "wb");
    if (f)
    {
	fwrite (buf, 1, (size_t)w * (size_t)h * 4, f);
	fclose (f);
    }
}

int NPU_Style_Init (int in_w, int in_h, const npu_style_config_t* cfg)
{
    char dll_path[MAX_PATH];
    char qnn_path[MAX_PATH];
    wchar_t wmodel[MAX_PATH];
    OrtGetApiBaseFn get_api_base;
    OrtTypeInfo* in_ti = NULL;
    OrtTypeInfo* out_ti = NULL;
    const OrtTensorTypeAndShapeInfo* in_si = NULL;
    const OrtTensorTypeAndShapeInfo* out_si = NULL;
    int64_t in_dims[4] = { 0, 0, 0, 0 };
    int64_t out_dims[4] = { 0, 0, 0, 0 };
    size_t in_elems;
    size_t out_elems;
    double t0, load_ms;

    if (g_active || !cfg || !cfg->model_path || !cfg->model_path[0])
	return 0;

    QueryPerformanceFrequency (&g_qpc_freq);

    if (cfg->ort_dir && cfg->ort_dir[0])
    {
	SetDllDirectoryA (cfg->ort_dir);
	snprintf (dll_path, sizeof (dll_path), "%s\\onnxruntime.dll", cfg->ort_dir);
	snprintf (qnn_path, sizeof (qnn_path), "%s\\QnnHtp.dll", cfg->ort_dir);
    }
    else
    {
	snprintf (dll_path, sizeof (dll_path), "onnxruntime.dll");
	snprintf (qnn_path, sizeof (qnn_path), "QnnHtp.dll");
    }

    g_ort_dll = LoadLibraryA (dll_path);
    if (!g_ort_dll)
    {
	fprintf (stderr, "NPU-Style: could not load %s (err=%lu); falling back to standard renderer\n",
		 dll_path, GetLastError ());
	return 0;
    }

    get_api_base = (OrtGetApiBaseFn)GetProcAddress (g_ort_dll, "OrtGetApiBase");
    if (!get_api_base)
    {
	fprintf (stderr, "NPU-Style: OrtGetApiBase not found in %s\n", dll_path);
	NPU_Style_Shutdown ();
	return 0;
    }

    g_ort = get_api_base ()->GetApi (ORT_API_VERSION);
    if (!g_ort)
    {
	fprintf (stderr, "NPU-Style: ONNX Runtime API version %d unavailable\n",
		 ORT_API_VERSION);
	NPU_Style_Shutdown ();
	return 0;
    }

    if (!NPU_Check (g_ort->CreateEnv (ORT_LOGGING_LEVEL_WARNING,
				      "raylib_doom_npu_style", &g_env),
		    "CreateEnv"))
	goto fail;

    if (!NPU_Check (g_ort->CreateSessionOptions (&g_opts), "CreateSessionOptions"))
	goto fail;

    if (!NPU_Check (g_ort->SetSessionGraphOptimizationLevel (g_opts, ORT_ENABLE_ALL),
		    "SetSessionGraphOptimizationLevel"))
	goto fail;

    g_using_npu = 0;
    if (!cfg->force_cpu)
    {
	const char* keys[] = {
	    "backend_path",
	    "htp_performance_mode",
	    "htp_graph_finalization_optimization_mode",
	    "enable_htp_fp16_precision"
	};
	const char* vals[] = {
	    qnn_path,
	    "burst",
	    "3",
	    "1"
	};
	OrtStatus* qnn_st = g_ort->SessionOptionsAppendExecutionProvider (
	    g_opts, "QNN", keys, vals, 4);
	if (qnn_st)
	{
	    const char* msg = g_ort->GetErrorMessage (qnn_st);
	    fprintf (stderr, "NPU-Style: QNN HTP unavailable (%s); falling back to standard renderer\n",
		     msg ? msg : "unknown");
	    g_ort->ReleaseStatus (qnn_st);
	    goto fail;
	}
	g_using_npu = 1;
    }
    else
    {
	g_ort->SetIntraOpNumThreads (g_opts, 4);
    }

    if (MultiByteToWideChar (CP_UTF8, 0, cfg->model_path, -1, wmodel, MAX_PATH) == 0)
    {
	fprintf (stderr, "NPU-Style: invalid model path\n");
	goto fail;
    }

    t0 = NPU_NowMs ();
    if (!NPU_Check (g_ort->CreateSession (g_env, wmodel, g_opts, &g_session),
		    "CreateSession"))
	goto fail;
    load_ms = NPU_NowMs () - t0;

    if (!NPU_Check (g_ort->GetAllocatorWithDefaultOptions (&g_alloc), "GetAllocator"))
	goto fail;
    if (!NPU_Check (g_ort->SessionGetInputName (g_session, 0, g_alloc, &g_in_name),
		    "SessionGetInputName"))
	goto fail;
    if (!NPU_Check (g_ort->SessionGetOutputName (g_session, 0, g_alloc, &g_out_name),
		    "SessionGetOutputName"))
	goto fail;

    if (!NPU_Check (g_ort->SessionGetInputTypeInfo (g_session, 0, &in_ti),
		    "SessionGetInputTypeInfo") ||
	!NPU_Check (g_ort->SessionGetOutputTypeInfo (g_session, 0, &out_ti),
		    "SessionGetOutputTypeInfo") ||
	!NPU_Check (g_ort->CastTypeInfoToTensorInfo (in_ti, &in_si), "CastIn") ||
	!NPU_Check (g_ort->CastTypeInfoToTensorInfo (out_ti, &out_si), "CastOut") ||
	!NPU_Check (g_ort->GetDimensions (in_si, in_dims, 4), "GetInDims") ||
	!NPU_Check (g_ort->GetDimensions (out_si, out_dims, 4), "GetOutDims"))
    {
	if (in_ti) g_ort->ReleaseTypeInfo (in_ti);
	if (out_ti) g_ort->ReleaseTypeInfo (out_ti);
	goto fail;
    }
    g_ort->ReleaseTypeInfo (in_ti);
    g_ort->ReleaseTypeInfo (out_ti);

    if (in_dims[1] != 3 || in_dims[2] != in_h || in_dims[3] != in_w ||
	out_dims[1] != 3 || out_dims[2] <= 0 || out_dims[3] <= 0)
    {
	fprintf (stderr, "NPU-Style: model shape mismatch: in=[%lld,%lld,%lld,%lld] out=[%lld,%lld,%lld,%lld]\n",
		 (long long)in_dims[0], (long long)in_dims[1],
		 (long long)in_dims[2], (long long)in_dims[3],
		 (long long)out_dims[0], (long long)out_dims[1],
		 (long long)out_dims[2], (long long)out_dims[3]);
	goto fail;
    }

    g_in_w = in_w;
    g_in_h = in_h;
    g_out_w = (int)out_dims[3];
    g_out_h = (int)out_dims[2];
    g_preserve_hud = cfg->preserve_hud;
    g_temporal_alpha = cfg->temporal_alpha;
    if (g_temporal_alpha < 0.0f) g_temporal_alpha = 0.0f;
    if (g_temporal_alpha > 0.95f) g_temporal_alpha = 0.95f;
    g_strength = cfg->strength;
    if (g_strength < 0.0f) g_strength = 0.0f;
    if (g_strength > 1.0f) g_strength = 1.0f;
    g_log_stats = cfg->log_stats;

    g_dump_dir[0] = '\0';
    g_dump_max = 0;
    g_dump_count = 0;
    g_frame_idx = 0;
    if (cfg->dump_dir && cfg->dump_dir[0] && cfg->dump_max > 0)
    {
	snprintf (g_dump_dir, sizeof (g_dump_dir), "%s", cfg->dump_dir);
	g_dump_max = cfg->dump_max;
    }

    in_elems = (size_t)3 * (size_t)g_in_w * (size_t)g_in_h;
    out_elems = (size_t)3 * (size_t)g_out_w * (size_t)g_out_h;

    g_in_nchw = (float*)calloc (in_elems, sizeof (float));
    g_out_nchw = (float*)calloc (out_elems, sizeof (float));
    g_out_rgba = (unsigned char*)malloc ((size_t)g_out_w * (size_t)g_out_h * 4);
    g_prev_in_rgba = (unsigned char*)malloc ((size_t)g_in_w * (size_t)g_in_h * 4);
    g_prev_out_rgba = (unsigned char*)malloc ((size_t)g_out_w * (size_t)g_out_h * 4);
    g_has_prev = 0;

    if (!g_in_nchw || !g_out_nchw || !g_out_rgba || !g_prev_in_rgba || !g_prev_out_rgba)
	goto fail;

    if (!NPU_Check (g_ort->CreateCpuMemoryInfo (OrtArenaAllocator, OrtMemTypeDefault,
						&g_mem_info),
		    "CreateCpuMemoryInfo"))
	goto fail;

    if (!NPU_Check (g_ort->CreateTensorWithDataAsOrtValue (
			g_mem_info, g_in_nchw, in_elems * sizeof (float),
			in_dims, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT,
			&g_in_tensor),
		    "CreateInTensor"))
	goto fail;

    if (!NPU_Check (g_ort->CreateTensorWithDataAsOrtValue (
			g_mem_info, g_out_nchw, out_elems * sizeof (float),
			out_dims, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT,
			&g_out_tensor),
		    "CreateOutTensor"))
	goto fail;

    g_stat_infer_sum = 0.0;
    g_stat_total_sum = 0.0;
    g_stat_min = 1e9;
    g_stat_max = 0.0;
    g_stat_frames = 0;
    g_active = 1;

    printf ("NPU-Style: %s active (%dx%d -> %dx%d, model=%s, load=%.1f ms, hud=%s, temporal=%.2f, strength=%.2f)\n",
	    g_using_npu ? "Hexagon NPU (QNN HTP)" : "Arm64 CPU fallback",
	    g_in_w, g_in_h, g_out_w, g_out_h, cfg->model_path, load_ms,
	    g_preserve_hud ? "preserved" : "styled",
	    g_temporal_alpha, g_strength);
    fflush (stdout);
    return 1;

fail:
    NPU_Style_Shutdown ();
    return 0;
}

int NPU_Style_Active (void)
{
    return g_active;
}

void NPU_Style_OutputSize (int* out_w, int* out_h)
{
    if (out_w) *out_w = g_out_w;
    if (out_h) *out_h = g_out_h;
}

const unsigned char* NPU_Style_Process (const unsigned char* rgba_in,
					int hud_active)
{
    const char* in_names[1];
    const char* out_names[1];
    double t_start, t_infer0, t_infer1, t_end;
    double infer_ms, total_ms;

    if (!g_active || !rgba_in)
	return NULL;

    t_start = NPU_NowMs ();

    RGBA_To_NCHW_F32 (rgba_in, g_in_w, g_in_h, g_in_nchw);

    in_names[0] = g_in_name;
    out_names[0] = g_out_name;

    t_infer0 = NPU_NowMs ();
    if (!NPU_Check (g_ort->Run (g_session, NULL,
				in_names, (const OrtValue* const*)&g_in_tensor, 1,
				out_names, 1, &g_out_tensor),
		    "Run"))
	return NULL;
    t_infer1 = NPU_NowMs ();

    NCHW_F32_To_RGBA (g_out_nchw, rgba_in, g_out_rgba);

    // Save raw & styled frame for motion-adaptive temporal blending on next frame
    memcpy (g_prev_in_rgba, rgba_in, (size_t)g_in_w * (size_t)g_in_h * 4);
    memcpy (g_prev_out_rgba, g_out_rgba, (size_t)g_out_w * (size_t)g_out_h * 4);
    g_has_prev = 1;

    if (g_preserve_hud && hud_active)
	Composite_Crisp_HUD (rgba_in, g_out_rgba);

    t_end = NPU_NowMs ();
    infer_ms = t_infer1 - t_infer0;
    total_ms = t_end - t_start;

    if (g_dump_max > 0 && g_dump_count < g_dump_max && hud_active)
    {
	char path_raw[600], path_styled[600];
	snprintf (path_raw, sizeof (path_raw), "%s\\raw_%04d.rgba",
		  g_dump_dir, g_dump_count);
	snprintf (path_styled, sizeof (path_styled), "%s\\styled_%04d.rgba",
		  g_dump_dir, g_dump_count);
	Dump_Raw_RGBA (path_raw, rgba_in, g_in_w, g_in_h);
	Dump_Raw_RGBA (path_styled, g_out_rgba, g_out_w, g_out_h);
	g_dump_count++;
    }
    g_frame_idx++;

    if (g_log_stats)
    {
	g_stat_infer_sum += infer_ms;
	g_stat_total_sum += total_ms;
	if (total_ms < g_stat_min) g_stat_min = total_ms;
	if (total_ms > g_stat_max) g_stat_max = total_ms;
	g_stat_frames++;

	if (g_stat_frames >= 35)
	{
	    double avg_infer = g_stat_infer_sum / g_stat_frames;
	    double avg_total = g_stat_total_sum / g_stat_frames;
	    printf ("NPU-Style [%s]: %d frames avg infer=%.2f ms total=%.2f ms (overhead=%.2f ms, min=%.2f max=%.2f, max_fps=%.1f)\n",
		    g_using_npu ? "NPU" : "CPU", g_stat_frames,
		    avg_infer, avg_total, avg_total - avg_infer,
		    g_stat_min, g_stat_max,
		    avg_total > 0.0 ? 1000.0 / avg_total : 0.0);
	    fflush (stdout);
	    g_stat_infer_sum = 0.0;
	    g_stat_total_sum = 0.0;
	    g_stat_min = 1e9;
	    g_stat_max = 0.0;
	    g_stat_frames = 0;
	}
    }

    return g_out_rgba;
}

void NPU_Style_Shutdown (void)
{
    g_active = 0;

    if (g_ort)
    {
	if (g_in_tensor) g_ort->ReleaseValue (g_in_tensor);
	if (g_out_tensor) g_ort->ReleaseValue (g_out_tensor);
	if (g_mem_info) g_ort->ReleaseMemoryInfo (g_mem_info);
	if (g_alloc && g_in_name) g_ort->AllocatorFree (g_alloc, g_in_name);
	if (g_alloc && g_out_name) g_ort->AllocatorFree (g_alloc, g_out_name);
	if (g_session) g_ort->ReleaseSession (g_session);
	if (g_opts) g_ort->ReleaseSessionOptions (g_opts);
	if (g_env) g_ort->ReleaseEnv (g_env);
    }

    g_in_tensor = NULL;
    g_out_tensor = NULL;
    g_mem_info = NULL;
    g_in_name = NULL;
    g_out_name = NULL;
    g_alloc = NULL;
    g_session = NULL;
    g_opts = NULL;
    g_env = NULL;
    g_ort = NULL;

    free (g_in_nchw);
    free (g_out_nchw);
    free (g_out_rgba);
    free (g_prev_in_rgba);
    free (g_prev_out_rgba);
    g_in_nchw = NULL;
    g_out_nchw = NULL;
    g_out_rgba = NULL;
    g_prev_in_rgba = NULL;
    g_prev_out_rgba = NULL;
    g_has_prev = 0;

    if (g_ort_dll)
    {
	FreeLibrary (g_ort_dll);
	g_ort_dll = NULL;
    }
}

#else

int NPU_Style_Init (int in_w, int in_h, const npu_style_config_t* cfg)
{
    (void)in_w; (void)in_h; (void)cfg;
    return 0;
}

int NPU_Style_Active (void) { return 0; }
void NPU_Style_OutputSize (int* out_w, int* out_h)
{
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
}
const unsigned char* NPU_Style_Process (const unsigned char* rgba_in, int hud_active)
{
    (void)rgba_in; (void)hud_active;
    return NULL;
}
void NPU_Style_Shutdown (void) {}

#endif
