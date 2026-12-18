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
//	Real-time neural super-resolution on the Qualcomm Hexagon NPU using
//	ONNX Runtime's C API with the QNN Execution Provider (HTP backend).
//
//	ONNX Runtime is loaded dynamically at runtime via LoadLibraryA /
//	GetProcAddress("OrtGetApiBase") so raylib_DOOM has zero link-time
//	dependency on onnxruntime.lib and falls back cleanly when the NPU
//	runtime or model is absent.
//
//	Supports both:
//	  - Single-pass native 320x200 -> 1280x800 models (1 NPU dispatch/frame)
//	  - Unmodified Qualcomm AI Hub 128x128 -> 512x512 models via overlapping
//	    3x2 tiling with interior cropping (zero visible tile seams).
//
//-----------------------------------------------------------------------------

#include "i_npu.h"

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

typedef struct
{
    int src_x, src_y;		// top-left of tile in native 320x200 input
    int copy_x0, copy_y0;	// interior crop start within tile (input coords)
    int copy_x1, copy_y1;	// interior crop end within tile (input coords)
} npu_tile_t;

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
static int			g_in_w;
static int			g_in_h;
static int			g_out_w;
static int			g_out_h;
static int			g_scale;
static int			g_model_in_w;
static int			g_model_in_h;
static int			g_model_out_w;
static int			g_model_out_h;
static int			g_tiled;
static int			g_preserve_hud;
static int			g_log_stats;

static unsigned char*		g_in_nchw;
static unsigned char*		g_out_nchw;
static unsigned char*		g_out_rgba;

static npu_tile_t		g_tiles[16];
static int			g_num_tiles;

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
	fprintf (stderr, "NPU: %s failed: %s\n", what, msg ? msg : "(unknown)");
	g_ort->ReleaseStatus (st);
	return 0;
    }
    return 1;
}

// Pack a (tile_w x tile_h) region starting at (sx, sy) of an RGBA8 frame
// into planar NCHW uint8 RGB [1, 3, tile_h, tile_w].
static void RGBA_To_NCHW (const unsigned char* rgba, int stride_w,
			  int sx, int sy, int tile_w, int tile_h,
			  unsigned char* dst)
{
    size_t plane = (size_t)tile_w * (size_t)tile_h;
    unsigned char* dst_r = dst;
    unsigned char* dst_g = dst + plane;
    unsigned char* dst_b = dst + plane * 2;
    int y, x;

    for (y = 0; y < tile_h; y++)
    {
	const unsigned char* row = rgba + ((size_t)(sy + y) * (size_t)stride_w + (size_t)sx) * 4;
	size_t off = (size_t)y * (size_t)tile_w;
	for (x = 0; x < tile_w; x++)
	{
	    dst_r[off + (size_t)x] = row[x * 4 + 0];
	    dst_g[off + (size_t)x] = row[x * 4 + 1];
	    dst_b[off + (size_t)x] = row[x * 4 + 2];
	}
    }
}

// Unpack planar NCHW uint8 RGB [1, 3, tile_out_h, tile_out_w] (cropped to
// [cx0..cx1) x [cy0..cy1) in output coords) into RGBA8 at (dst_x, dst_y).
static void NCHW_To_RGBA (const unsigned char* src, int tile_out_w, int tile_out_h,
			  int cx0, int cy0, int cx1, int cy1,
			  unsigned char* rgba, int dst_stride_w, int dst_x, int dst_y)
{
    size_t plane = (size_t)tile_out_w * (size_t)tile_out_h;
    const unsigned char* src_r = src;
    const unsigned char* src_g = src + plane;
    const unsigned char* src_b = src + plane * 2;
    int y, x;

    for (y = cy0; y < cy1; y++)
    {
	size_t soff = (size_t)y * (size_t)tile_out_w;
	unsigned char* drow = rgba + ((size_t)(dst_y + (y - cy0)) * (size_t)dst_stride_w
				      + (size_t)dst_x) * 4;
	for (x = cx0; x < cx1; x++)
	{
	    unsigned char* p = drow + (size_t)(x - cx0) * 4;
	    p[0] = src_r[soff + (size_t)x];
	    p[1] = src_g[soff + (size_t)x];
	    p[2] = src_b[soff + (size_t)x];
	    p[3] = 255;
	}
    }
}

// Overwrite the bottom DOOM_HUD_ROWS rows with crisp integer nearest-neighbor
// scaling so 1px pixel-art HUD digits and the status bar stay razor-sharp.
static void CopyHudNearest (const unsigned char* rgba_in, unsigned char* rgba_out)
{
    int start_y = g_in_h - DOOM_HUD_ROWS;
    int y, x, sy, sx;

    if (start_y < 0)
	return;

    for (y = start_y; y < g_in_h; y++)
    {
	const unsigned char* srow = rgba_in + (size_t)y * (size_t)g_in_w * 4;
	for (sy = 0; sy < g_scale; sy++)
	{
	    unsigned char* drow = rgba_out
		+ (size_t)(y * g_scale + sy) * (size_t)g_out_w * 4;
	    for (x = 0; x < g_in_w; x++)
	    {
		const unsigned char* sp = srow + (size_t)x * 4;
		for (sx = 0; sx < g_scale; sx++)
		{
		    unsigned char* dp = drow + (size_t)(x * g_scale + sx) * 4;
		    dp[0] = sp[0];
		    dp[1] = sp[1];
		    dp[2] = sp[2];
		    dp[3] = 255;
		}
	    }
	}
    }
}

// Build an overlapping tile grid that covers in_w x in_h with model_in_w x model_in_h tiles,
// cropping each tile at midpoints of overlaps so border padding artifacts never appear.
static int BuildTiles (void)
{
    int cols, rows;
    int xs[4], ys[4];
    int c, r;

    if (g_model_in_w > g_in_w || g_model_in_h > g_in_h)
	return 0;

    cols = (g_in_w + g_model_in_w - 1) / g_model_in_w;
    rows = (g_in_h + g_model_in_h - 1) / g_model_in_h;
    if (cols > 4 || rows > 4)
	return 0;

    for (c = 0; c < cols; c++)
    {
	if (cols == 1)
	    xs[c] = 0;
	else
	    xs[c] = (c * (g_in_w - g_model_in_w)) / (cols - 1);
    }
    for (r = 0; r < rows; r++)
    {
	if (rows == 1)
	    ys[r] = 0;
	else
	    ys[r] = (r * (g_in_h - g_model_in_h)) / (rows - 1);
    }

    g_num_tiles = 0;
    for (r = 0; r < rows; r++)
    {
	int y_start = (r == 0) ? 0 : (ys[r - 1] + g_model_in_h + ys[r]) / 2;
	int y_end   = (r == rows - 1) ? g_in_h : (ys[r] + g_model_in_h + ys[r + 1]) / 2;
	for (c = 0; c < cols; c++)
	{
	    int x_start = (c == 0) ? 0 : (xs[c - 1] + g_model_in_w + xs[c]) / 2;
	    int x_end   = (c == cols - 1) ? g_in_w : (xs[c] + g_model_in_w + xs[c + 1]) / 2;
	    npu_tile_t* t = &g_tiles[g_num_tiles++];
	    t->src_x   = xs[c];
	    t->src_y   = ys[r];
	    t->copy_x0 = x_start - xs[c];
	    t->copy_y0 = y_start - ys[r];
	    t->copy_x1 = x_end   - xs[c];
	    t->copy_y1 = y_end   - ys[r];
	}
    }
    return 1;
}

int NPU_Init (int in_w, int in_h, const char* model_path,
	      const char* ort_dir, int preserve_hud, int log_stats)
{
    char dll_path[MAX_PATH];
    char qnn_path[MAX_PATH];
    wchar_t model_w[MAX_PATH];
    OrtGetApiBaseFn get_api_base;
    const OrtApiBase* base;
    OrtTypeInfo* in_ti = NULL;
    OrtTypeInfo* out_ti = NULL;
    const OrtTensorTypeAndShapeInfo* in_tsi = NULL;
    const OrtTensorTypeAndShapeInfo* out_tsi = NULL;
    ONNXTensorElementDataType in_type, out_type;
    int64_t in_dims[4] = {0}, out_dims[4] = {0};
    size_t in_ndims = 0, out_ndims = 0;
    size_t in_bytes, out_bytes;
    const char* qnn_keys[4];
    const char* qnn_vals[4];
    double t0;

    if (g_active)
	return 1;

    QueryPerformanceFrequency (&g_qpc_freq);
    g_in_w = in_w;
    g_in_h = in_h;
    g_preserve_hud = preserve_hud;
    g_log_stats = log_stats;
    g_stat_min = 1e9;
    g_stat_max = 0.0;

    if (ort_dir && ort_dir[0])
    {
	SetDllDirectoryA (ort_dir);
	snprintf (dll_path, sizeof (dll_path), "%s\\onnxruntime.dll", ort_dir);
	snprintf (qnn_path, sizeof (qnn_path), "%s\\QnnHtp.dll", ort_dir);
    }
    else
    {
	snprintf (dll_path, sizeof (dll_path), "onnxruntime.dll");
	snprintf (qnn_path, sizeof (qnn_path), "QnnHtp.dll");
    }

    g_ort_dll = LoadLibraryA (dll_path);
    if (!g_ort_dll)
    {
	fprintf (stderr, "NPU: could not load %s (err=%lu); falling back to standard renderer\n",
		 dll_path, GetLastError ());
	return 0;
    }

    get_api_base = (OrtGetApiBaseFn)GetProcAddress (g_ort_dll, "OrtGetApiBase");
    if (!get_api_base)
    {
	fprintf (stderr, "NPU: OrtGetApiBase not found in %s\n", dll_path);
	NPU_Shutdown ();
	return 0;
    }

    base = get_api_base ();
    g_ort = base ? base->GetApi (ORT_API_VERSION) : NULL;
    if (!g_ort)
    {
	fprintf (stderr, "NPU: ONNX Runtime API version %d unavailable (DLL version %s)\n",
		 ORT_API_VERSION, base ? base->GetVersionString () : "?");
	NPU_Shutdown ();
	return 0;
    }

    if (!NPU_Check (g_ort->CreateEnv (ORT_LOGGING_LEVEL_WARNING, "raylib_doom_npu", &g_env),
		    "CreateEnv")
	|| !NPU_Check (g_ort->CreateSessionOptions (&g_opts), "CreateSessionOptions"))
    {
	NPU_Shutdown ();
	return 0;
    }

    g_ort->SetSessionGraphOptimizationLevel (g_opts, ORT_ENABLE_ALL);

    qnn_keys[0] = "backend_path";
    qnn_vals[0] = qnn_path;
    qnn_keys[1] = "htp_performance_mode";
    qnn_vals[1] = "burst";
    qnn_keys[2] = "htp_graph_finalization_optimization_mode";
    qnn_vals[2] = "3";

    if (!NPU_Check (g_ort->SessionOptionsAppendExecutionProvider (
			g_opts, "QNN", qnn_keys, qnn_vals, 3),
		    "AppendExecutionProvider(QNN)"))
    {
	NPU_Shutdown ();
	return 0;
    }

    if (MultiByteToWideChar (CP_UTF8, 0, model_path, -1, model_w, MAX_PATH) <= 0)
    {
	fprintf (stderr, "NPU: invalid model path '%s'\n", model_path);
	NPU_Shutdown ();
	return 0;
    }

    t0 = NPU_NowMs ();
    if (!NPU_Check (g_ort->CreateSession (g_env, model_w, g_opts, &g_session), "CreateSession"))
    {
	NPU_Shutdown ();
	return 0;
    }

    if (!NPU_Check (g_ort->GetAllocatorWithDefaultOptions (&g_alloc), "GetAllocator")
	|| !NPU_Check (g_ort->SessionGetInputName (g_session, 0, g_alloc, &g_in_name), "InputName")
	|| !NPU_Check (g_ort->SessionGetOutputName (g_session, 0, g_alloc, &g_out_name), "OutputName")
	|| !NPU_Check (g_ort->SessionGetInputTypeInfo (g_session, 0, &in_ti), "InputTypeInfo")
	|| !NPU_Check (g_ort->SessionGetOutputTypeInfo (g_session, 0, &out_ti), "OutputTypeInfo"))
    {
	if (in_ti) g_ort->ReleaseTypeInfo (in_ti);
	if (out_ti) g_ort->ReleaseTypeInfo (out_ti);
	NPU_Shutdown ();
	return 0;
    }

    g_ort->CastTypeInfoToTensorInfo (in_ti, &in_tsi);
    g_ort->CastTypeInfoToTensorInfo (out_ti, &out_tsi);
    g_ort->GetTensorElementType (in_tsi, &in_type);
    g_ort->GetTensorElementType (out_tsi, &out_type);
    g_ort->GetDimensionsCount (in_tsi, &in_ndims);
    g_ort->GetDimensionsCount (out_tsi, &out_ndims);
    if (in_ndims == 4) g_ort->GetDimensions (in_tsi, in_dims, 4);
    if (out_ndims == 4) g_ort->GetDimensions (out_tsi, out_dims, 4);
    g_ort->ReleaseTypeInfo (in_ti);
    g_ort->ReleaseTypeInfo (out_ti);

    if (in_ndims != 4 || out_ndims != 4
	|| in_dims[0] != 1 || in_dims[1] != 3
	|| out_dims[0] != 1 || out_dims[1] != 3
	|| in_type != ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT8
	|| out_type != ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT8)
    {
	fprintf (stderr, "NPU: unsupported model tensor signature (expected uint8 [1,3,H,W])\n");
	NPU_Shutdown ();
	return 0;
    }

    g_model_in_h  = (int)in_dims[2];
    g_model_in_w  = (int)in_dims[3];
    g_model_out_h = (int)out_dims[2];
    g_model_out_w = (int)out_dims[3];

    if (g_model_in_w <= 0 || g_model_in_h <= 0
	|| (g_model_out_w % g_model_in_w) != 0
	|| (g_model_out_h % g_model_in_h) != 0
	|| (g_model_out_w / g_model_in_w) != (g_model_out_h / g_model_in_h))
    {
	fprintf (stderr, "NPU: non-uniform upscale factor (%dx%d -> %dx%d)\n",
		 g_model_in_w, g_model_in_h, g_model_out_w, g_model_out_h);
	NPU_Shutdown ();
	return 0;
    }

    g_scale = g_model_out_w / g_model_in_w;
    g_out_w = g_in_w * g_scale;
    g_out_h = g_in_h * g_scale;

    if (g_model_in_w == g_in_w && g_model_in_h == g_in_h)
    {
	g_tiled = 0;
    }
    else
    {
	g_tiled = 1;
	if (!BuildTiles ())
	{
	    fprintf (stderr, "NPU: cannot tile %dx%d frame with %dx%d model\n",
		     g_in_w, g_in_h, g_model_in_w, g_model_in_h);
	    NPU_Shutdown ();
	    return 0;
	}
    }

    in_bytes  = (size_t)3 * (size_t)g_model_in_w  * (size_t)g_model_in_h;
    out_bytes = (size_t)3 * (size_t)g_model_out_w * (size_t)g_model_out_h;
    g_in_nchw  = (unsigned char*)calloc (1, in_bytes);
    g_out_nchw = (unsigned char*)calloc (1, out_bytes);
    g_out_rgba = (unsigned char*)calloc (1, (size_t)g_out_w * (size_t)g_out_h * 4);

    if (!g_in_nchw || !g_out_nchw || !g_out_rgba
	|| !NPU_Check (g_ort->CreateCpuMemoryInfo (OrtArenaAllocator, OrtMemTypeDefault, &g_mem_info),
		       "CreateCpuMemoryInfo")
	|| !NPU_Check (g_ort->CreateTensorWithDataAsOrtValue (
			   g_mem_info, g_in_nchw, in_bytes, in_dims, 4,
			   ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT8, &g_in_tensor),
		       "CreateInputTensor")
	|| !NPU_Check (g_ort->CreateTensorWithDataAsOrtValue (
			   g_mem_info, g_out_nchw, out_bytes, out_dims, 4,
			   ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT8, &g_out_tensor),
		       "CreateOutputTensor"))
    {
	NPU_Shutdown ();
	return 0;
    }

    g_active = 1;
    printf ("NPU: Hexagon HTP active (ORT %s, %dx%d -> %dx%d %dx, %s, loaded in %.1f ms)\n",
	    base->GetVersionString (), g_in_w, g_in_h, g_out_w, g_out_h, g_scale,
	    g_tiled ? "tiled" : "single-pass", NPU_NowMs () - t0);
    return 1;
}

int NPU_Active (void)
{
    return g_active;
}

void NPU_OutputSize (int* out_w, int* out_h)
{
    if (out_w) *out_w = g_out_w;
    if (out_h) *out_h = g_out_h;
}

const unsigned char* NPU_Upscale (const unsigned char* rgba_in, int hud_active)
{
    const char* in_names[1];
    const char* out_names[1];
    const OrtValue* inputs[1];
    OrtValue* outputs[1];
    double t_start, t_infer0, infer_ms = 0.0, total_ms;

    if (!g_active || !rgba_in)
	return NULL;

    in_names[0]  = g_in_name;
    out_names[0] = g_out_name;
    inputs[0]    = g_in_tensor;
    outputs[0]   = g_out_tensor;

    t_start = NPU_NowMs ();

    if (!g_tiled)
    {
	RGBA_To_NCHW (rgba_in, g_in_w, 0, 0, g_in_w, g_in_h, g_in_nchw);
	t_infer0 = NPU_NowMs ();
	if (!NPU_Check (g_ort->Run (g_session, NULL, in_names, inputs, 1,
				    out_names, 1, outputs), "Run"))
	    return NULL;
	infer_ms = NPU_NowMs () - t_infer0;
	NCHW_To_RGBA (g_out_nchw, g_out_w, g_out_h, 0, 0, g_out_w, g_out_h,
		      g_out_rgba, g_out_w, 0, 0);
    }
    else
    {
	int i;
	for (i = 0; i < g_num_tiles; i++)
	{
	    const npu_tile_t* t = &g_tiles[i];
	    RGBA_To_NCHW (rgba_in, g_in_w, t->src_x, t->src_y,
			  g_model_in_w, g_model_in_h, g_in_nchw);
	    t_infer0 = NPU_NowMs ();
	    if (!NPU_Check (g_ort->Run (g_session, NULL, in_names, inputs, 1,
					out_names, 1, outputs), "Run(tile)"))
		return NULL;
	    infer_ms += NPU_NowMs () - t_infer0;
	    NCHW_To_RGBA (g_out_nchw, g_model_out_w, g_model_out_h,
			  t->copy_x0 * g_scale, t->copy_y0 * g_scale,
			  t->copy_x1 * g_scale, t->copy_y1 * g_scale,
			  g_out_rgba, g_out_w,
			  (t->src_x + t->copy_x0) * g_scale,
			  (t->src_y + t->copy_y0) * g_scale);
	}
    }

    if (g_preserve_hud && hud_active)
	CopyHudNearest (rgba_in, g_out_rgba);

    total_ms = NPU_NowMs () - t_start;
    if (g_log_stats)
    {
	g_stat_infer_sum += infer_ms;
	g_stat_total_sum += total_ms;
	if (total_ms < g_stat_min) g_stat_min = total_ms;
	if (total_ms > g_stat_max) g_stat_max = total_ms;
	g_stat_frames++;
	if (g_stat_frames >= 35)
	{
	    printf ("NPU: 35 frames avg: infer=%.2f ms, total=%.2f ms (min=%.2f, max=%.2f)\n",
		    g_stat_infer_sum / g_stat_frames,
		    g_stat_total_sum / g_stat_frames,
		    g_stat_min, g_stat_max);
	    g_stat_infer_sum = 0.0;
	    g_stat_total_sum = 0.0;
	    g_stat_min = 1e9;
	    g_stat_max = 0.0;
	    g_stat_frames = 0;
	}
    }

    return g_out_rgba;
}

void NPU_Shutdown (void)
{
    g_active = 0;

    if (g_ort)
    {
	if (g_in_tensor)  g_ort->ReleaseValue (g_in_tensor);
	if (g_out_tensor) g_ort->ReleaseValue (g_out_tensor);
	if (g_mem_info)   g_ort->ReleaseMemoryInfo (g_mem_info);
	if (g_alloc)
	{
	    if (g_in_name)  g_ort->AllocatorFree (g_alloc, g_in_name);
	    if (g_out_name) g_ort->AllocatorFree (g_alloc, g_out_name);
	}
	if (g_session) g_ort->ReleaseSession (g_session);
	if (g_opts)    g_ort->ReleaseSessionOptions (g_opts);
	if (g_env)     g_ort->ReleaseEnv (g_env);
    }

    g_in_tensor  = NULL;
    g_out_tensor = NULL;
    g_mem_info   = NULL;
    g_in_name    = NULL;
    g_out_name   = NULL;
    g_alloc      = NULL;
    g_session    = NULL;
    g_opts       = NULL;
    g_env        = NULL;
    g_ort        = NULL;

    free (g_in_nchw);  g_in_nchw  = NULL;
    free (g_out_nchw); g_out_nchw = NULL;
    free (g_out_rgba); g_out_rgba = NULL;

    if (g_ort_dll)
    {
	FreeLibrary (g_ort_dll);
	g_ort_dll = NULL;
    }
}

#else

int NPU_Init (int in_w, int in_h, const char* model_path,
	      const char* ort_dir, int preserve_hud, int log_stats)
{
    (void)in_w; (void)in_h; (void)model_path;
    (void)ort_dir; (void)preserve_hud; (void)log_stats;
    return 0;
}

int NPU_Active (void) { return 0; }
void NPU_OutputSize (int* out_w, int* out_h) { if (out_w) *out_w = 0; if (out_h) *out_h = 0; }
const unsigned char* NPU_Upscale (const unsigned char* rgba_in, int hud_active)
{
    (void)rgba_in; (void)hud_active;
    return NULL;
}
void NPU_Shutdown (void) {}

#endif
