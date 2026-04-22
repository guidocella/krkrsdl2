//---------------------------------------------------------------------------
/*
	TVP2 ( T Visual Presenter 2 )  A script authoring tool
	Copyright (C) 2000 W.Dee <dee@kikyou.info> and contributors

	See details of license at "license.txt"
*/
//---------------------------------------------------------------------------
// Video Overlay support implementation (SDL2 / FFmpeg backend)
//---------------------------------------------------------------------------
#ifndef VideoOvlImplH
#define VideoOvlImplH
//---------------------------------------------------------------------------
#include "tjsNative.h"
#include "WindowIntf.h"
#include "VideoOvlIntf.h"
#include "StorageIntf.h"
#include "voMode.h"
#include "NativeEventQueue.h"

#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
#include <SDL.h>
#include <deque>
#include <vector>
extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
#include <libswresample/swresample.h>
#include <libavutil/time.h>
}
#endif // KRKRSDL2_ENABLE_VIDEOOVERLAY

//---------------------------------------------------------------------------
// Custom NativeEvent message codes for VideoOverlay
//---------------------------------------------------------------------------
#define KRKRSDL2_VO_EV_FRAME_UPDATE  1
#define KRKRSDL2_VO_EV_ENDED         2

//---------------------------------------------------------------------------
#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
class tTJSNI_VideoOverlay;

struct TVPFFmpegPlayer
{
	// FFmpeg contexts
	AVFormatContext  *fmt_ctx    = nullptr;
	AVIOContext      *avio_ctx   = nullptr;  // custom IO backed by TJS stream
	tTJSBinaryStream *stream     = nullptr;  // owned; freed in Close()
	AVCodecContext   *vid_ctx   = nullptr;
	AVCodecContext   *aud_ctx   = nullptr;
	SwsContext       *sws_ctx   = nullptr;
	SwrContext       *swr_ctx   = nullptr;
	int               vid_stream = -1;
	int               aud_stream = -1;

	// Video info
	int     frame_width  = 0;
	int     frame_height = 0;
	double  fps          = 0.0;
	int64_t total_time   = 0;   // ms

	// Frame delivery (BGRA pixels, FFmpeg top-down order)
	std::vector<uint8_t> frame_buf;
	bool    new_frame   = false;
	int     cur_frame   = 0;

	// Audio
	SDL_AudioDeviceID audio_dev   = 0;
	SDL_AudioSpec     audio_spec  = {};
	SDL_mutex        *audio_mutex = nullptr;
	std::deque<std::vector<uint8_t>> audio_queue;
	size_t  audio_queue_bytes = 0;
	int     volume            = 100000;  // 0..100000 TVP scale
	bool    audio_disabled    = false;

	// Playback state
	enum class State { Unloaded, Stopped, Playing, Paused } state = State::Unloaded;
	double  play_rate    = 1.0;
	bool    loop         = false;

	// Seek
	bool    seek_requested = false;
	int64_t seek_target_ms = 0;

	// Stop frame
	int     stop_frame     = -1;

	// Thread synchronisation
	SDL_Thread *thread  = nullptr;
	SDL_mutex  *mutex   = nullptr;
	SDL_cond   *wakeup  = nullptr;

	bool    quit = false;

	// Owning overlay (for posting NativeEvents back to main thread)
	tTJSNI_VideoOverlay *owner = nullptr;

	// SDL overlay texture — used when Layer1/Layer2 are both null (vomOverlay mode)
	SDL_Texture *ov_texture    = nullptr;
	int          ov_tex_width  = 0;
	int          ov_tex_height = 0;

	// Playback clock: media_pts_seconds = (SDL_GetTicks64() - clock_origin_ticks) / 1000 * play_rate + clock_origin_pts
	uint64_t clock_origin_ticks = 0;
	double   clock_origin_pts   = 0.0;

	TVPFFmpegPlayer() = default;
	TVPFFmpegPlayer(const TVPFFmpegPlayer &) = delete;
	TVPFFmpegPlayer &operator=(const TVPFFmpegPlayer &) = delete;
};
#endif // KRKRSDL2_ENABLE_VIDEOOVERLAY

//---------------------------------------------------------------------------
// tTJSNI_VideoOverlay : VideoOverlay Native Instance
//---------------------------------------------------------------------------
class tTJSNI_VideoOverlay : public tTJSNI_BaseVideoOverlay
{
	typedef tTJSNI_BaseVideoOverlay inherited;

	NativeEventQueue<tTJSNI_VideoOverlay> EventQueue;

	class tTJSNI_BaseLayer *Layer1;
	class tTJSNI_BaseLayer *Layer2;
	tTVPVideoOverlayMode    Mode;
	bool    Loop;
	bool    IsPrepare;
	int     SegLoopStartFrame;
	int     SegLoopEndFrame;
	bool    IsEventPast;
	int     EventFrame;
	tTVPRect Rect;
	bool    Visible;
	bool    rect_explicitly_set = false; // true once game calls Set(Left/Top/Width/Height/Bounds/Position/Size)

#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
	TVPFFmpegPlayer *Player;

	static int   DecodeThread(void *data);
	static void  AudioCallback(void *userdata, Uint8 *stream, int len);
	void         DeliverVideoFrame();
#endif

public:
	tTJSNI_VideoOverlay();
	tjs_error TJS_INTF_METHOD Construct(tjs_int numparams, tTJSVariant **param,
		iTJSDispatch2 *tjs_obj);
	void TJS_INTF_METHOD Invalidate();

public:
	void Open(const ttstr &name);
	void Close();
	void Shutdown();
	void Disconnect();

	void Play();
	void Stop();
	void Pause();
	void Rewind();
	void Prepare();

	void SetSegmentLoop(int comeFrame, int goFrame);
	void CancelSegmentLoop() { SegLoopStartFrame = -1; SegLoopEndFrame = -1; }
	void SetPeriodEvent(int eventFrame);

	void SetStopFrame(tjs_int f);
	void SetDefaultStopFrame();
	tjs_int GetStopFrame();

	void SetRectangleToVideoOverlay();
	void SetPosition(tjs_int left, tjs_int top);
	void SetSize(tjs_int width, tjs_int height);
	void SetBounds(const tTVPRect &rect);

	void SetLeft(tjs_int l);
	tjs_int GetLeft() const { return Rect.left; }
	void SetTop(tjs_int t);
	tjs_int GetTop() const { return Rect.top; }
	void SetWidth(tjs_int w);
	tjs_int GetWidth() const { return Rect.get_width(); }
	void SetHeight(tjs_int h);
	tjs_int GetHeight() const { return Rect.get_height(); }

	void SetVisible(bool b);
	bool GetVisible() const { return Visible; }

	void SetTimePosition(tjs_uint64 p);
	tjs_uint64 GetTimePosition();

	void SetFrame(tjs_int f);
	tjs_int GetFrame();

	tjs_real GetFPS();
	tjs_int  GetNumberOfFrame();
	tjs_int64 GetTotalTime();

	void SetLoop(bool b);
	bool GetLoop() const { return Loop; }

	void SetLayer1(tTJSNI_BaseLayer *l);
	tTJSNI_BaseLayer *GetLayer1() { return Layer1; }
	void SetLayer2(tTJSNI_BaseLayer *l);
	tTJSNI_BaseLayer *GetLayer2() { return Layer2; }

	void SetMode(tTVPVideoOverlayMode m);
	tTVPVideoOverlayMode GetMode() { return Mode; }

	tjs_real GetPlayRate();
	void     SetPlayRate(tjs_real r);

	tjs_int GetSegmentLoopStartFrame() { return SegLoopStartFrame; }
	tjs_int GetSegmentLoopEndFrame()   { return SegLoopEndFrame; }
	tjs_int GetPeriodEventFrame()      { return EventFrame; }

	tjs_int  GetAudioBalance();
	void     SetAudioBalance(tjs_int b);
	tjs_int  GetAudioVolume();
	void     SetAudioVolume(tjs_int v);

	tjs_uint GetNumberOfAudioStream();
	void     SelectAudioStream(tjs_uint n);
	tjs_int  GetEnabledAudioStream();
	void     DisableAudioStream();

	tjs_uint GetNumberOfVideoStream();
	void     SelectVideoStream(tjs_uint n);
	tjs_int  GetEnabledVideoStream();
	void     SetMixingLayer(tTJSNI_BaseLayer *l);
	void     ResetMixingBitmap();

	void     SetMixingMovieAlpha(tjs_real a);
	tjs_real GetMixingMovieAlpha();
	void     SetMixingMovieBGColor(tjs_uint col);
	tjs_uint GetMixingMovieBGColor();

	tjs_real GetContrastRangeMin();
	tjs_real GetContrastRangeMax();
	tjs_real GetContrastDefaultValue();
	tjs_real GetContrastStepSize();
	tjs_real GetContrast();
	void     SetContrast(tjs_real v);

	tjs_real GetBrightnessRangeMin();
	tjs_real GetBrightnessRangeMax();
	tjs_real GetBrightnessDefaultValue();
	tjs_real GetBrightnessStepSize();
	tjs_real GetBrightness();
	void     SetBrightness(tjs_real v);

	tjs_real GetHueRangeMin();
	tjs_real GetHueRangeMax();
	tjs_real GetHueDefaultValue();
	tjs_real GetHueStepSize();
	tjs_real GetHue();
	void     SetHue(tjs_real v);

	tjs_real GetSaturationRangeMin();
	tjs_real GetSaturationRangeMax();
	tjs_real GetSaturationDefaultValue();
	tjs_real GetSaturationStepSize();
	tjs_real GetSaturation();
	void     SetSaturation(tjs_real v);

	tjs_int GetOriginalWidth();
	tjs_int GetOriginalHeight();

	void ResetOverlayParams();
	void SetRectOffset(tjs_int ofsx, tjs_int ofsy);
	void DetachVideoOverlay();

private:
	void WndProc(NativeEvent &ev);
	void ClearWndProcMessages();
};
//---------------------------------------------------------------------------

#endif // VideoOvlImplH
