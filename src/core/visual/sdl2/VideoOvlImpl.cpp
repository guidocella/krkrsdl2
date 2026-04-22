//---------------------------------------------------------------------------
/*
	TVP2 ( T Visual Presenter 2 )  A script authoring tool
	Copyright (C) 2000 W.Dee <dee@kikyou.info> and contributors

	See details of license at "license.txt"
*/
//---------------------------------------------------------------------------
// Video Overlay support implementation (SDL2 / FFmpeg backend)
//---------------------------------------------------------------------------

#include "tjsCommHead.h"

#include <algorithm>
#include "MsgIntf.h"
#include "VideoOvlImpl.h"
#include "DebugIntf.h"
#include "LayerIntf.h"
#include "LayerBitmapIntf.h"
#include "SysInitIntf.h"
#include "StorageImpl.h"
#include "PluginImpl.h"
#include "WaveImpl.h"
#include "Application.h"
#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
#include "TVPWindow.h"
#endif

//---------------------------------------------------------------------------
// Portable MulDiv: computes (a * b) / c using 64-bit intermediate.
// Must be defined before DeliverVideoFrame which uses it.
//---------------------------------------------------------------------------
static inline int TVPMulDiv(int a, int b, int c)
{
	if (c == 0) return 0;
	return (int)(((int64_t)a * b) / c);
}

//---------------------------------------------------------------------------
// Global overlay registry (for shutdown)
//---------------------------------------------------------------------------
static std::vector<tTJSNI_VideoOverlay *> TVPVideoOverlayVector;

static void TVPAddVideoOverlay(tTJSNI_VideoOverlay *ovl)
{
	TVPVideoOverlayVector.push_back(ovl);
}

static void TVPRemoveVideoOverlay(tTJSNI_VideoOverlay *ovl)
{
	auto i = std::find(TVPVideoOverlayVector.begin(), TVPVideoOverlayVector.end(), ovl);
	if (i != TVPVideoOverlayVector.end())
		TVPVideoOverlayVector.erase(i);
}

static void TVPShutdownVideoOverlay()
{
	for (auto *ovl : TVPVideoOverlayVector)
		ovl->Shutdown();
}

static tTVPAtExit TVPShutdownVideoOverlayAtExit(TVP_ATEXIT_PRI_PREPARE, TVPShutdownVideoOverlay);

//---------------------------------------------------------------------------
// Helpers
//---------------------------------------------------------------------------
#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY

// Convert TVP volume (0..100000) to SDL volume (0..SDL_MIX_MAXVOLUME)
static int TVPVolumeToSDL(int tvp_vol)
{
	if (tvp_vol <= 0)     return 0;
	if (tvp_vol >= 100000) return SDL_MIX_MAXVOLUME;
	return (int)((double)tvp_vol / 100000.0 * SDL_MIX_MAXVOLUME + 0.5);
}

// Size of audio pre-buffer (bytes): cap at ~250 ms to avoid excessive latency
static const size_t kAudioQueueMaxBytes = 1024 * 96;  // ~96 KB

//---------------------------------------------------------------------------
// Audio callback — runs on SDL's audio thread
//---------------------------------------------------------------------------
void tTJSNI_VideoOverlay::AudioCallback(void *userdata, Uint8 *stream, int len)
{
	TVPFFmpegPlayer *p = static_cast<TVPFFmpegPlayer *>(userdata);
	SDL_memset(stream, 0, len);

	SDL_LockMutex(p->audio_mutex);
	int sdl_vol = TVPVolumeToSDL(p->volume);
	int remaining = len;
	Uint8 *dst = stream;

	while (remaining > 0 && !p->audio_queue.empty())
	{
		auto &chunk = p->audio_queue.front();
		int avail = (int)chunk.size();
		int copy  = std::min(avail, remaining);
		SDL_MixAudioFormat(dst, chunk.data(), p->audio_spec.format, copy, sdl_vol);
		dst       += copy;
		remaining -= copy;

		if (copy == avail)
		{
			p->audio_queue_bytes -= chunk.size();
			p->audio_queue.pop_front();
		}
		else
		{
			// Consume partial chunk
			std::vector<uint8_t> leftover(chunk.begin() + copy, chunk.end());
			p->audio_queue_bytes -= chunk.size();
			p->audio_queue.pop_front();
			p->audio_queue_bytes += leftover.size();
			p->audio_queue.push_front(std::move(leftover));
			break;
		}
	}
	SDL_UnlockMutex(p->audio_mutex);
}

//---------------------------------------------------------------------------
// Decode thread — runs on a dedicated SDL thread
//---------------------------------------------------------------------------
int tTJSNI_VideoOverlay::DecodeThread(void *data)
{
	TVPFFmpegPlayer *p = static_cast<TVPFFmpegPlayer *>(data);

	AVPacket *pkt   = av_packet_alloc();
	AVFrame  *frame = av_frame_alloc();
	if (!pkt || !frame)
	{
		av_packet_free(&pkt);
		av_frame_free(&frame);
		return -1;
	}

	// Allocate a temporary BGRA frame for sws_scale output
	AVFrame *bgra_frame = av_frame_alloc();
	if (bgra_frame)
	{
		bgra_frame->format = AV_PIX_FMT_BGRA;
		bgra_frame->width  = p->frame_width;
		bgra_frame->height = p->frame_height;
		av_frame_get_buffer(bgra_frame, 0);
	}

	// The playback clock: expected media time at the next frame presentation
	// We use SDL_GetTicks64() for wall clock.
	auto get_media_time_ms = [&]() -> double {
		// Returns current expected media position in ms
		if (p->state != TVPFFmpegPlayer::State::Playing)
			return p->clock_origin_pts * 1000.0;
		uint64_t now = SDL_GetTicks64();
		double elapsed_sec = (double)(now - p->clock_origin_ticks) / 1000.0;
		return (p->clock_origin_pts + elapsed_sec * p->play_rate) * 1000.0;
	};

	while (!p->quit)
	{
		SDL_LockMutex(p->mutex);

		// Handle seek requests
		if (p->seek_requested)
		{
			int64_t target_ts = av_rescale_q(
				p->seek_target_ms,
				AVRational{1, 1000},
				p->fmt_ctx->streams[p->vid_stream >= 0 ? p->vid_stream : 0]->time_base);

			av_seek_frame(p->fmt_ctx, -1,
				av_rescale(p->seek_target_ms, AV_TIME_BASE, 1000),
				AVSEEK_FLAG_BACKWARD);

			if (p->vid_stream >= 0 && p->vid_ctx)
				avcodec_flush_buffers(p->vid_ctx);
			if (p->aud_stream >= 0 && p->aud_ctx)
				avcodec_flush_buffers(p->aud_ctx);

			// Flush audio queue
			SDL_LockMutex(p->audio_mutex);
			p->audio_queue.clear();
			p->audio_queue_bytes = 0;
			SDL_UnlockMutex(p->audio_mutex);

			// Reset clock origin to the seek target
			p->clock_origin_pts   = p->seek_target_ms / 1000.0;
			p->clock_origin_ticks = SDL_GetTicks64();

			p->seek_requested = false;
		}

		// Wait while paused/stopped (without spinning)
		while (!p->quit && !p->seek_requested &&
		       p->state != TVPFFmpegPlayer::State::Playing)
		{
			SDL_CondWait(p->wakeup, p->mutex);
		}

		SDL_UnlockMutex(p->mutex);

		if (p->quit) break;

		// Wait if audio queue is too full (back-pressure to avoid runaway buffering)
		{
			SDL_LockMutex(p->audio_mutex);
			bool audio_full = (p->audio_queue_bytes >= kAudioQueueMaxBytes);
			SDL_UnlockMutex(p->audio_mutex);
			if (audio_full)
			{
				SDL_Delay(5);
				continue;
			}
		}

		// Read the next packet
		int ret = av_read_frame(p->fmt_ctx, pkt);
		if (ret == AVERROR_EOF || ret == AVERROR(EAGAIN))
		{
			// Drain remaining frames from each decoder
			bool drained_video = false;
			bool drained_audio = false;

			if (p->vid_stream >= 0 && p->vid_ctx)
			{
				avcodec_send_packet(p->vid_ctx, nullptr); // flush
				while (avcodec_receive_frame(p->vid_ctx, frame) == 0)
				{
					av_frame_unref(frame);
				}
				drained_video = true;
			}
			if (p->aud_stream >= 0 && p->aud_ctx)
			{
				avcodec_send_packet(p->aud_ctx, nullptr);
				while (avcodec_receive_frame(p->aud_ctx, frame) == 0)
				{
					av_frame_unref(frame);
				}
				drained_audio = true;
			}

			// Post ENDED event to main thread
			NativeEvent ev(KRKRSDL2_VO_EV_ENDED);
			p->owner->EventQueue.PostEvent(ev);

			// Wait for main thread to handle it (loop or stop)
			SDL_LockMutex(p->mutex);
			while (!p->quit && !p->seek_requested &&
			       p->state != TVPFFmpegPlayer::State::Playing)
			{
				SDL_CondWait(p->wakeup, p->mutex);
			}
			SDL_UnlockMutex(p->mutex);
			continue;
		}
		else if (ret < 0)
		{
			// Unrecoverable read error — log and stop
			char errbuf[256] = {};
			av_strerror(ret, errbuf, sizeof(errbuf));
			TVPAddLog(ttstr(TJS_W("VideoOverlay: av_read_frame error: ")) + ttstr(errbuf));
			// Post ENDED so the main thread transitions to Stop
			NativeEvent ev_err(KRKRSDL2_VO_EV_ENDED);
			p->owner->EventQueue.PostEvent(ev_err);
			break;
		}

		// ---- Video packet ----
		if (pkt->stream_index == p->vid_stream && p->vid_ctx && bgra_frame)
		{
			ret = avcodec_send_packet(p->vid_ctx, pkt);
			if (ret < 0 && ret != AVERROR(EAGAIN))
			{
				char errbuf[256] = {};
				av_strerror(ret, errbuf, sizeof(errbuf));
				TVPAddLog(ttstr(TJS_W("VideoOverlay: video send_packet error: ")) + ttstr(errbuf));
				av_packet_unref(pkt);
				continue;
			}

			while (avcodec_receive_frame(p->vid_ctx, frame) == 0)
			{
				// Convert to BGRA
				sws_scale(p->sws_ctx,
				          (const uint8_t *const *)frame->data, frame->linesize,
				          0, p->frame_height,
				          bgra_frame->data, bgra_frame->linesize);

				// Compute PTS in milliseconds
				double pts_sec = 0.0;
				int64_t best_pts = frame->best_effort_timestamp;
				if (best_pts != AV_NOPTS_VALUE)
					pts_sec = best_pts * av_q2d(p->fmt_ctx->streams[p->vid_stream]->time_base);
				double pts_ms = pts_sec * 1000.0;

				// Frame pacing: sleep until the wall clock matches this frame's PTS
				{
					uint64_t now = SDL_GetTicks64();
					double elapsed_sec = (double)(now - p->clock_origin_ticks) / 1000.0;
					double current_media_sec = p->clock_origin_pts + elapsed_sec * p->play_rate;
					double diff_sec = pts_sec - current_media_sec;

					if (diff_sec > 0.005)
					{
						// Cap sleep to avoid stalling on large jumps
						uint32_t sleep_ms = (uint32_t)std::min(diff_sec * 1000.0 / p->play_rate, 500.0);
						SDL_Delay(sleep_ms);
					}
					// If diff_sec < -0.5 the frame is very late; still show it
					// (skip only if extremely behind — for now always show)
				}

				// Write decoded frame to shared buffer under mutex
				SDL_LockMutex(p->mutex);
				size_t frame_bytes = (size_t)p->frame_width * p->frame_height * 4;
				if (p->frame_buf.size() == frame_bytes)
				{
					memcpy(p->frame_buf.data(),
					       bgra_frame->data[0],
					       frame_bytes);
					p->new_frame = true;
					p->cur_frame++;
				}
				SDL_UnlockMutex(p->mutex);

				// Check stop_frame
				if (p->stop_frame >= 0 && p->cur_frame >= p->stop_frame)
				{
					// Post ended to pause at stop frame
					NativeEvent ev(KRKRSDL2_VO_EV_ENDED);
					p->owner->EventQueue.PostEvent(ev);
					av_frame_unref(frame);
					goto next_packet;
				}

				// Notify main thread
				{
					NativeEvent ev(KRKRSDL2_VO_EV_FRAME_UPDATE);
					p->owner->EventQueue.PostEvent(ev);
				}

				av_frame_unref(frame);
			}
		}
		// ---- Audio packet ----
		else if (pkt->stream_index == p->aud_stream && p->aud_ctx && p->audio_dev != 0 && !p->audio_disabled)
		{
			ret = avcodec_send_packet(p->aud_ctx, pkt);
			if (ret < 0 && ret != AVERROR(EAGAIN))
			{
				char errbuf[256] = {};
				av_strerror(ret, errbuf, sizeof(errbuf));
				TVPAddLog(ttstr(TJS_W("VideoOverlay: audio send_packet error: ")) + ttstr(errbuf));
				av_packet_unref(pkt);
				continue;
			}

			while (avcodec_receive_frame(p->aud_ctx, frame) == 0)
			{
				int out_samples = av_rescale_rnd(
					swr_get_delay(p->swr_ctx, p->aud_ctx->sample_rate) + frame->nb_samples,
					p->audio_spec.freq,
					p->aud_ctx->sample_rate,
					AV_ROUND_UP);

				int bytes_per_sample = av_get_bytes_per_sample(AV_SAMPLE_FMT_S16);
				int channels = p->audio_spec.channels;
				std::vector<uint8_t> pcm(out_samples * bytes_per_sample * channels);
				uint8_t *out_ptr = pcm.data();

				int converted = swr_convert(p->swr_ctx,
				                            &out_ptr, out_samples,
				                            (const uint8_t **)frame->data, frame->nb_samples);
				if (converted > 0)
				{
					size_t actual = (size_t)converted * bytes_per_sample * channels;
					pcm.resize(actual);

					SDL_LockMutex(p->audio_mutex);
					p->audio_queue.push_back(std::move(pcm));
					p->audio_queue_bytes += actual;
					SDL_UnlockMutex(p->audio_mutex);
				}

				av_frame_unref(frame);
			}
		}

next_packet:
		av_packet_unref(pkt);
	}

	av_frame_free(&bgra_frame);
	av_frame_free(&frame);
	av_packet_free(&pkt);
	return 0;
}

//---------------------------------------------------------------------------
// DeliverVideoFrame — called from WndProc on the main thread
// Copies the latest decoded frame into Layer1 and/or Layer2.
//---------------------------------------------------------------------------
void tTJSNI_VideoOverlay::DeliverVideoFrame()
{
	if (!Player) return;

	SDL_LockMutex(Player->mutex);
	bool have_frame = Player->new_frame;
	Player->new_frame = false;
	int w = Player->frame_width;
	int h = Player->frame_height;
	int frame = Player->cur_frame;
	std::vector<uint8_t> local_buf = Player->frame_buf;
	SDL_UnlockMutex(Player->mutex);

	if (!have_frame || w <= 0 || h <= 0) return;

	// Handle segment loop
	if (!IsPrepare && SegLoopEndFrame > 0 && frame >= SegLoopEndFrame)
	{
		SetFrame(SegLoopStartFrame > 0 ? SegLoopStartFrame : 0);
		FirePeriodEvent(perSegLoop);
		return;
	}

	// ── Layer path (vomLayer mode) ──────────────────────────────────────────
	// Write pixels directly into the TVP layer bitmap.
	//
	// GetMainImagePixelBufferForWrite() returns GetScanLine(0), which is the
	// TOP scanline in TVP's coordinate system (y=0 at top).
	// GetScanLine(l) = Bits + (height - l - 1) * pitch, so:
	//   GetScanLine(0) = Bits + (h-1)*pitch  — highest address in the buffer.
	// Moving to the next TVP scanline (y+1) means subtracting one pitch:
	//   GetScanLine(y) = GetScanLine(0) - y * pitch = buf_base - y * pitch.
	//
	// FFmpeg frame_buf is top-down: row 0 is topmost.
	// Therefore: TVP_scanline(y) ← FFmpeg_row(y)  via  buf_base - y*pitch.
	bool layers_written = false;

	auto write_to_layer = [&](tTJSNI_BaseLayer *layer) {
		if (!layer) return;

		if ((int)layer->GetImageWidth()  != w || (int)layer->GetImageHeight() != h)
			layer->SetImageSize(w, h);
		if ((int)layer->GetWidth()  != w || (int)layer->GetHeight() != h)
			layer->SetSize(w, h);

		int pitch = layer->GetMainImagePixelBufferPitch();
		if (pitch <= 0) return;

		uint8_t *buf_base = static_cast<uint8_t *>(layer->GetMainImagePixelBufferForWrite());
		if (!buf_base) return;

		const uint8_t *src = local_buf.data();
		for (int y = 0; y < h; y++)
			memcpy(buf_base - (ptrdiff_t)y * pitch,
			       src      + (ptrdiff_t)y * w * 4,
			       (size_t)w * 4);

		layer->Update();
		layers_written = true;
	};

	write_to_layer(Layer1);
	write_to_layer(Layer2);

	// ── SDL underlay texture path ───────────────────────────────────────────
	// Used when no layers are assigned (vomOverlay / default mode).
	//
	// The video lives in its own ARGB streaming texture registered with
	// TVPWindowWindow. TickBeat renders it BEFORE the game texture (which uses
	// SDL_BLENDMODE_BLEND), so transparent game pixels let the video show through
	// and opaque game pixels (text, dialogs) appear on top. We never call
	// SDL_RenderPresent here — TickBeat owns the full render cycle.
	//
	// Coordinate mapping:
	//   - Rect is in logical (inner) space.
	//   - dest_rect (LastSentDrawDeviceDestRect or full logical size for no-zoom)
	//     is already expressed in the same coordinate space SDL_RenderCopy uses.
	//   - zoom_n/zoom_d scale logical Rect to physical pixels (KRKRSDL2_ENABLE_ZOOM)
	//     or stay 1/1 when SDL_RenderSetLogicalSize is active (no zoom).
	//   - If the game never called SetSize/SetPosition, use the full logical area.
	if (!layers_written)
	{
		SDL_Renderer *renderer = TVPGetCurrentSDLRenderer();
		if (renderer)
		{
			// ── (Re)create the video texture when dimensions change ────────
			if (!Player->ov_texture ||
			    Player->ov_tex_width  != w ||
			    Player->ov_tex_height != h)
			{
				if (Player->ov_texture)
				{
					// Unregister stale texture before destroying it
					TVPClearWindowVideoUnderlay();
					SDL_DestroyTexture(Player->ov_texture);
					Player->ov_texture = nullptr;
				}
				// ARGB8888 matches both FFmpeg's BGRA output (same byte layout
				// on little-endian) and the game surface/texture format.
				Player->ov_texture = SDL_CreateTexture(
					renderer,
					SDL_PIXELFORMAT_ARGB8888,
					SDL_TEXTUREACCESS_STREAMING,
					w, h);
				Player->ov_tex_width  = w;
				Player->ov_tex_height = h;
			}

			if (Player->ov_texture)
			{
				// Upload frame — frame_buf is top-down BGRA (= ARGB8888 on LE)
				SDL_UpdateTexture(Player->ov_texture, nullptr,
				                  local_buf.data(), w * 4);

				// Register as underlay — TickBeat renders it before game texture.
				// Pass the logical Rect so the window can recompute the physical dst
				// each frame using its live zoom/viewport, fixing stale coordinates
				// that previously caused video to appear small in the top-left.
				SDL_Rect logic_rect = {};
				logic_rect.x = rect_explicitly_set ? Rect.left        : 0;
				logic_rect.y = rect_explicitly_set ? Rect.top         : 0;
				logic_rect.w = rect_explicitly_set ? Rect.get_width() : 0;
				logic_rect.h = rect_explicitly_set ? Rect.get_height(): 0;
				TVPSetWindowVideoUnderlay(Player->ov_texture, logic_rect, rect_explicitly_set);
				TVPMarkWindowForVideoUpdate();
			}
		}
	}

	FireFrameUpdateEvent(frame);

	// Period event
	if (!IsPrepare)
	{
		if (EventFrame >= 0 && !IsEventPast && frame >= EventFrame)
		{
			IsEventPast = true;
			FirePeriodEvent(perPeriod);
		}
	}
	else
	{
		FirePeriodEvent(perPrepare);
		Pause();
		Rewind();
		IsPrepare = false;
	}
}

#endif // KRKRSDL2_ENABLE_VIDEOOVERLAY

//---------------------------------------------------------------------------
// tTJSNI_VideoOverlay
//---------------------------------------------------------------------------
tTJSNI_VideoOverlay::tTJSNI_VideoOverlay()
: EventQueue(this, &tTJSNI_VideoOverlay::WndProc)
{
	Rect.left   = 0;
	Rect.top    = 0;
	Rect.right  = 320;
	Rect.bottom = 240;
	Visible     = false;
	Layer1       = nullptr;
	Layer2       = nullptr;
	Mode         = vomOverlay;
	Loop         = false;
	IsPrepare    = false;
	SegLoopStartFrame = -1;
	SegLoopEndFrame   = -1;
	IsEventPast  = false;
	EventFrame   = -1;

#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
	Player = nullptr;
#endif

	EventQueue.Allocate();
	TVPAddVideoOverlay(this);
}

//---------------------------------------------------------------------------
tjs_error TJS_INTF_METHOD
tTJSNI_VideoOverlay::Construct(tjs_int numparams, tTJSVariant **param,
	iTJSDispatch2 *tjs_obj)
{
	tjs_error hr = inherited::Construct(numparams, param, tjs_obj);
	if (TJS_FAILED(hr)) return hr;
	return TJS_S_OK;
}

//---------------------------------------------------------------------------
void TJS_INTF_METHOD tTJSNI_VideoOverlay::Invalidate()
{
	inherited::Invalidate();
	Close();
	TVPRemoveVideoOverlay(this);
	EventQueue.Deallocate();
}

//---------------------------------------------------------------------------
// AVIOContext callbacks backed by tTJSBinaryStream
//---------------------------------------------------------------------------

#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
static int TVPAVIORead(void *opaque, uint8_t *buf, int buf_size)
{
	tTJSBinaryStream *stream = static_cast<tTJSBinaryStream *>(opaque);
	tjs_uint n = stream->Read(buf, (tjs_uint)buf_size);
	return (n == 0) ? AVERROR_EOF : (int)n;
}

static int64_t TVPAVIOSeek(void *opaque, int64_t offset, int whence)
{
	tTJSBinaryStream *stream = static_cast<tTJSBinaryStream *>(opaque);
	if ((whence & ~AVSEEK_FORCE) == AVSEEK_SIZE)
		return (int64_t)stream->GetSize();
	int tjs_whence;
	switch (whence & ~AVSEEK_FORCE)
	{
	case SEEK_SET: tjs_whence = TJS_BS_SEEK_SET; break;
	case SEEK_CUR: tjs_whence = TJS_BS_SEEK_CUR; break;
	case SEEK_END: tjs_whence = TJS_BS_SEEK_END; break;
	default: return -1;
	}
	return (int64_t)stream->Seek(offset, tjs_whence);
}
#endif // KRKRSDL2_ENABLE_VIDEOOVERLAY

//---------------------------------------------------------------------------
void tTJSNI_VideoOverlay::Open(const ttstr &_name)
{
#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
	Close();

	if (!Window) TVPThrowExceptionMessage(TVPWindowAlreadyMissing);

	// Open the storage through the TVP virtual filesystem so that any
	// storage medium (plain files, XP3 archives, etc.) is supported.
	// We then wrap it in a custom AVIOContext so FFmpeg can read it
	// directly without needing to copy the file to disk.
	ttstr name(_name);
	tTJSBinaryStream *raw_stream = nullptr;
	try
	{
		raw_stream = TVPCreateStream(name);
	}
	catch (...)
	{
		TVPThrowExceptionMessage(TVPCannotOpenStorage, _name);
	}

	// Allocate player
	Player = new TVPFFmpegPlayer();
	Player->owner = this;
	Player->mutex       = SDL_CreateMutex();
	Player->wakeup      = SDL_CreateCond();
	Player->audio_mutex = SDL_CreateMutex();
	Player->loop        = Loop;
	Player->stream      = raw_stream;

	// Build AVIOContext wrapping the TJS stream
	const int avio_buf_size = 65536;
	uint8_t *avio_buf = static_cast<uint8_t *>(av_malloc(avio_buf_size));
	if (!avio_buf)
	{
		delete Player; Player = nullptr;
		TVPThrowExceptionMessage(TVPCannotOpenStorage, _name);
	}
	AVIOContext *avio_ctx = avio_alloc_context(
		avio_buf, avio_buf_size,
		0,              // write_flag = 0 (read-only)
		raw_stream,     // opaque
		TVPAVIORead, nullptr, TVPAVIOSeek);
	if (!avio_ctx)
	{
		av_free(avio_buf);
		delete Player; Player = nullptr;
		TVPThrowExceptionMessage(TVPCannotOpenStorage, _name);
	}
	Player->avio_ctx = avio_ctx;

	// Open format context using the custom AVIO context
	Player->fmt_ctx = avformat_alloc_context();
	Player->fmt_ctx->pb = avio_ctx;
	// Tell FFmpeg we own the AVIOContext so it does not try to avio_close() it.
	Player->fmt_ctx->flags |= AVFMT_FLAG_CUSTOM_IO;
	{
		int open_ret = avformat_open_input(&Player->fmt_ctx, nullptr, nullptr, nullptr);
		if (open_ret < 0)
		{
			char errbuf[256] = {};
			av_strerror(open_ret, errbuf, sizeof(errbuf));
			TVPAddLog(ttstr(TJS_W("VideoOverlay: avformat_open_input failed: ")) + ttstr(errbuf));
			delete Player; Player = nullptr;
			TVPThrowExceptionMessage(TVPCannotOpenStorage, _name);
		}
	}

	if (avformat_find_stream_info(Player->fmt_ctx, nullptr) < 0)
	{
		delete Player; Player = nullptr;
		TVPThrowExceptionMessage(TVPCannotOpenStorage, _name);
	}

	// Seek back to the beginning: avformat_find_stream_info reads ahead
	// arbitrarily, so the first av_read_frame would start mid-file otherwise.
	av_seek_frame(Player->fmt_ctx, -1, 0, AVSEEK_FLAG_BACKWARD);

	// Find best video and audio streams
	Player->vid_stream = av_find_best_stream(Player->fmt_ctx, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
	Player->aud_stream = av_find_best_stream(Player->fmt_ctx, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);

	// Open video codec
	if (Player->vid_stream >= 0)
	{
		AVStream *vs = Player->fmt_ctx->streams[Player->vid_stream];
		const AVCodec *codec = avcodec_find_decoder(vs->codecpar->codec_id);
		if (codec)
		{
			Player->vid_ctx = avcodec_alloc_context3(codec);
			avcodec_parameters_to_context(Player->vid_ctx, vs->codecpar);
			if (avcodec_open2(Player->vid_ctx, codec, nullptr) < 0)
			{
				avcodec_free_context(&Player->vid_ctx);
				Player->vid_stream = -1;
			}
			else
			{
				Player->frame_width  = Player->vid_ctx->width;
				Player->frame_height = Player->vid_ctx->height;
				Player->frame_buf.resize((size_t)Player->frame_width * Player->frame_height * 4, 0);

				// Compute FPS
				AVRational fr = vs->avg_frame_rate;
				if (fr.den > 0 && fr.num > 0)
					Player->fps = av_q2d(fr);
				else if (vs->r_frame_rate.den > 0 && vs->r_frame_rate.num > 0)
					Player->fps = av_q2d(vs->r_frame_rate);
				else
					Player->fps = 24.0;

				// Create sws context: decoded format → BGRA
				Player->sws_ctx = sws_getContext(
					Player->frame_width, Player->frame_height, Player->vid_ctx->pix_fmt,
					Player->frame_width, Player->frame_height, AV_PIX_FMT_BGRA,
					SWS_BILINEAR, nullptr, nullptr, nullptr);
			}
		}
	}

	// Open audio codec
	if (Player->aud_stream >= 0)
	{
		AVStream *as = Player->fmt_ctx->streams[Player->aud_stream];
		const AVCodec *codec = avcodec_find_decoder(as->codecpar->codec_id);
		if (codec)
		{
			Player->aud_ctx = avcodec_alloc_context3(codec);
			avcodec_parameters_to_context(Player->aud_ctx, as->codecpar);
			if (avcodec_open2(Player->aud_ctx, codec, nullptr) < 0)
			{
				avcodec_free_context(&Player->aud_ctx);
				Player->aud_stream = -1;
			}
			else
			{
				// Open SDL audio device
				SDL_AudioSpec wanted = {};
				wanted.freq     = Player->aud_ctx->sample_rate;
				wanted.format   = AUDIO_S16SYS;
				// ch_layout was added in FFmpeg 5.1; use channels on older builds
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(59, 24, 100)
				wanted.channels = (Uint8)std::min(Player->aud_ctx->ch_layout.nb_channels, 2);
#else
				wanted.channels = (Uint8)std::min((int)Player->aud_ctx->channels, 2);
#endif
				wanted.samples  = 1024;
				wanted.callback = AudioCallback;
				wanted.userdata = Player;

				Player->audio_dev = SDL_OpenAudioDevice(nullptr, 0, &wanted, &Player->audio_spec, 0);
				if (Player->audio_dev != 0)
				{
					// Build swr context: decoded → S16 stereo at device rate
					// swr_alloc_set_opts2 (AVChannelLayout API) requires FFmpeg >= 5.1
					// (libswresample >= 4.5). Fall back to the deprecated channel-count
					// API on older builds.
#if LIBSWRESAMPLE_VERSION_INT >= AV_VERSION_INT(4, 5, 100)
					Player->swr_ctx = swr_alloc();
					AVChannelLayout out_layout = AV_CHANNEL_LAYOUT_STEREO;
					if (Player->audio_spec.channels == 1)
						out_layout = AV_CHANNEL_LAYOUT_MONO;
					AVChannelLayout in_layout = Player->aud_ctx->ch_layout;
					swr_alloc_set_opts2(&Player->swr_ctx,
					                    &out_layout, AV_SAMPLE_FMT_S16, Player->audio_spec.freq,
					                    &in_layout,  Player->aud_ctx->sample_fmt, Player->aud_ctx->sample_rate,
					                    0, nullptr);
#else
					int64_t out_ch_layout = (Player->audio_spec.channels == 1)
					    ? AV_CH_LAYOUT_MONO : AV_CH_LAYOUT_STEREO;
					int64_t in_ch_layout = Player->aud_ctx->channel_layout
					    ? Player->aud_ctx->channel_layout
					    : av_get_default_channel_layout(Player->aud_ctx->channels);
					Player->swr_ctx = swr_alloc_set_opts(nullptr,
					    out_ch_layout, AV_SAMPLE_FMT_S16,        Player->audio_spec.freq,
					    in_ch_layout,  Player->aud_ctx->sample_fmt, Player->aud_ctx->sample_rate,
					    0, nullptr);
#endif
					if (swr_init(Player->swr_ctx) < 0)
					{
						swr_free(&Player->swr_ctx);
						SDL_CloseAudioDevice(Player->audio_dev);
						Player->audio_dev = 0;
					}
					else
					{
						SDL_PauseAudioDevice(Player->audio_dev, 1); // start paused
					}
				}
			}
		}
	}

	// Total duration
	if (Player->fmt_ctx->duration != AV_NOPTS_VALUE)
		Player->total_time = (int64_t)(Player->fmt_ctx->duration / (AV_TIME_BASE / 1000));

	// Start decode thread
	Player->state = TVPFFmpegPlayer::State::Stopped;
	Player->thread = SDL_CreateThread(DecodeThread, "TVPVideoOverlayDecode", Player);
	if (!Player->thread)
	{
		delete Player; Player = nullptr;
		TVPThrowExceptionMessage(TVPCannotOpenStorage, _name);
	}

	SetStatus(tTVPVideoOverlayStatus::Stop);
#else
	(void)_name;
#endif
}

//---------------------------------------------------------------------------
void tTJSNI_VideoOverlay::Close()
{
#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
	if (!Player) return;

	// Signal the thread to quit
	SDL_LockMutex(Player->mutex);
	Player->quit  = true;
	Player->state = TVPFFmpegPlayer::State::Stopped;
	SDL_CondBroadcast(Player->wakeup);
	SDL_UnlockMutex(Player->mutex);

	// Wait for thread to exit
	if (Player->thread)
	{
		SDL_WaitThread(Player->thread, nullptr);
		Player->thread = nullptr;
	}

	// Stop and close audio
	if (Player->audio_dev != 0)
	{
		SDL_PauseAudioDevice(Player->audio_dev, 1);
		SDL_CloseAudioDevice(Player->audio_dev);
		Player->audio_dev = 0;
	}

	// Unregister underlay from window before destroying the texture
	TVPClearWindowVideoUnderlay();
	if (Player->ov_texture)
	{
		SDL_DestroyTexture(Player->ov_texture);
		Player->ov_texture = nullptr;
	}

	// Free FFmpeg resources
	swr_free(&Player->swr_ctx);
	sws_freeContext(Player->sws_ctx); Player->sws_ctx = nullptr;
	avcodec_free_context(&Player->vid_ctx);
	avcodec_free_context(&Player->aud_ctx);
	avformat_close_input(&Player->fmt_ctx);

	// Free the custom AVIO context.
	// IMPORTANT: avformat_close_input does NOT close/free fmt_ctx->pb when
	// AVFMT_FLAG_CUSTOM_IO is set, so we must do it manually.
	// avio_context_free does NOT free the internal buffer either; we must
	// av_freep the buffer first, then free the context.
	if (Player->avio_ctx)
	{
		av_freep(&Player->avio_ctx->buffer);
		avio_context_free(&Player->avio_ctx);
	}

	// Free the underlying TJS stream
	if (Player->stream)
	{
		delete Player->stream;
		Player->stream = nullptr;
	}

	// Free sync primitives
	SDL_DestroyCond(Player->wakeup);
	SDL_DestroyMutex(Player->mutex);
	SDL_DestroyMutex(Player->audio_mutex);

	delete Player;
	Player = nullptr;

	SetStatus(tTVPVideoOverlayStatus::Unload);
	rect_explicitly_set = false;
#endif
}

//---------------------------------------------------------------------------
void tTJSNI_VideoOverlay::Shutdown()
{
	bool prev = CanDeliverEvents;
	CanDeliverEvents = false;
	Close();
	CanDeliverEvents = prev;
}

//---------------------------------------------------------------------------
void tTJSNI_VideoOverlay::Disconnect()
{
	Shutdown();
	Window = nullptr;
}

//---------------------------------------------------------------------------
void tTJSNI_VideoOverlay::Play()
{
#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
	if (!Player) return;

	SDL_LockMutex(Player->mutex);
	Player->state = TVPFFmpegPlayer::State::Playing;
	// Reset clock origin so timing is correct after resume
	Player->clock_origin_ticks = SDL_GetTicks64();
	Player->clock_origin_pts   = (double)Player->cur_frame / (Player->fps > 0 ? Player->fps : 24.0);
	SDL_CondBroadcast(Player->wakeup);
	SDL_UnlockMutex(Player->mutex);

	if (Player->audio_dev != 0)
		SDL_PauseAudioDevice(Player->audio_dev, 0);

	SetStatus(tTVPVideoOverlayStatus::Play);
#endif
}

//---------------------------------------------------------------------------
void tTJSNI_VideoOverlay::Stop()
{
#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
	if (!Player) return;

	SDL_LockMutex(Player->mutex);
	Player->state = TVPFFmpegPlayer::State::Stopped;
	SDL_CondBroadcast(Player->wakeup);
	SDL_UnlockMutex(Player->mutex);

	if (Player->audio_dev != 0)
		SDL_PauseAudioDevice(Player->audio_dev, 1);

	SetStatus(tTVPVideoOverlayStatus::Stop);
#endif
}

//---------------------------------------------------------------------------
void tTJSNI_VideoOverlay::Pause()
{
#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
	if (!Player) return;

	SDL_LockMutex(Player->mutex);
	if (Player->state == TVPFFmpegPlayer::State::Playing)
	{
		// Freeze the media clock
		Player->clock_origin_pts =
			Player->clock_origin_pts +
			(double)(SDL_GetTicks64() - Player->clock_origin_ticks) / 1000.0 * Player->play_rate;
		Player->clock_origin_ticks = SDL_GetTicks64();
		Player->state = TVPFFmpegPlayer::State::Paused;
	}
	SDL_CondBroadcast(Player->wakeup);
	SDL_UnlockMutex(Player->mutex);

	if (Player->audio_dev != 0)
		SDL_PauseAudioDevice(Player->audio_dev, 1);

	SetStatus(tTVPVideoOverlayStatus::Pause);
#endif
}

//---------------------------------------------------------------------------
void tTJSNI_VideoOverlay::Rewind()
{
#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
	if (!Player) return;

	SDL_LockMutex(Player->mutex);
	Player->seek_requested = true;
	Player->seek_target_ms = 0;
	Player->cur_frame      = 0;
	Player->clock_origin_pts   = 0.0;
	Player->clock_origin_ticks = SDL_GetTicks64();
	SDL_CondBroadcast(Player->wakeup);
	SDL_UnlockMutex(Player->mutex);

	if (EventFrame >= 0 && IsEventPast)
		IsEventPast = false;
#endif
}

//---------------------------------------------------------------------------
void tTJSNI_VideoOverlay::Prepare()
{
#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
	if (!Player) return;
	Rewind();
	IsPrepare = true;
	Play();
#endif
}

//---------------------------------------------------------------------------
void tTJSNI_VideoOverlay::SetSegmentLoop(int comeFrame, int goFrame)
{
	SegLoopStartFrame = comeFrame;
	SegLoopEndFrame   = goFrame;
}

//---------------------------------------------------------------------------
void tTJSNI_VideoOverlay::SetPeriodEvent(int eventFrame)
{
	EventFrame = eventFrame;
	IsEventPast = (eventFrame >= 0 && eventFrame <= GetFrame());
}

//---------------------------------------------------------------------------
void tTJSNI_VideoOverlay::SetRectangleToVideoOverlay() {}
void tTJSNI_VideoOverlay::ResetOverlayParams()         {}
void tTJSNI_VideoOverlay::DetachVideoOverlay()         {}

//---------------------------------------------------------------------------
void tTJSNI_VideoOverlay::SetPosition(tjs_int left, tjs_int top)
{
	Rect.set_offsets(left, top);
	rect_explicitly_set = true;
}
void tTJSNI_VideoOverlay::SetSize(tjs_int width, tjs_int height)
{
	Rect.set_size(width, height);
	rect_explicitly_set = true;
}
void tTJSNI_VideoOverlay::SetBounds(const tTVPRect &rect) { Rect = rect; rect_explicitly_set = true; }
void tTJSNI_VideoOverlay::SetLeft(tjs_int l)   { Rect.set_offsets(l, Rect.top); rect_explicitly_set = true; }
void tTJSNI_VideoOverlay::SetTop(tjs_int t)    { Rect.set_offsets(Rect.left, t); rect_explicitly_set = true; }
void tTJSNI_VideoOverlay::SetWidth(tjs_int w)  { Rect.right  = Rect.left + w; rect_explicitly_set = true; }
void tTJSNI_VideoOverlay::SetHeight(tjs_int h) { Rect.bottom = Rect.top  + h; rect_explicitly_set = true; }

//---------------------------------------------------------------------------
void tTJSNI_VideoOverlay::SetVisible(bool b)
{
	Visible = b;
}

//---------------------------------------------------------------------------
void tTJSNI_VideoOverlay::SetTimePosition(tjs_uint64 p)
{
#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
	if (!Player) return;

	SDL_LockMutex(Player->mutex);
	Player->seek_requested = true;
	Player->seek_target_ms = (int64_t)p / 1000; // p is in 100-ns units (TVP); convert to ms
	// Actually TVP time is in 100-nanosecond units per VideoOvlIntf.cpp SetPosition usage.
	// 1 ms = 10000 TVP units, so:
	Player->seek_target_ms = (int64_t)p / 10000;
	Player->clock_origin_pts   = Player->seek_target_ms / 1000.0;
	Player->clock_origin_ticks = SDL_GetTicks64();
	SDL_CondBroadcast(Player->wakeup);
	SDL_UnlockMutex(Player->mutex);
#endif
}

//---------------------------------------------------------------------------
tjs_uint64 tTJSNI_VideoOverlay::GetTimePosition()
{
#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
	if (!Player) return 0;
	// Return in 100-ns TVP units
	SDL_LockMutex(Player->mutex);
	double pts_sec = Player->clock_origin_pts;
	if (Player->state == TVPFFmpegPlayer::State::Playing)
		pts_sec += (double)(SDL_GetTicks64() - Player->clock_origin_ticks) / 1000.0 * Player->play_rate;
	SDL_UnlockMutex(Player->mutex);
	return (tjs_uint64)(pts_sec * 10000000.0); // seconds → 100-ns units
#else
	return 0;
#endif
}

//---------------------------------------------------------------------------
void tTJSNI_VideoOverlay::SetFrame(tjs_int f)
{
#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
	if (!Player) return;
	double fps = Player->fps > 0.0 ? Player->fps : 24.0;
	int64_t target_ms = (int64_t)(f / fps * 1000.0);

	SDL_LockMutex(Player->mutex);
	Player->seek_requested = true;
	Player->seek_target_ms = target_ms;
	Player->cur_frame      = f;
	Player->clock_origin_pts   = target_ms / 1000.0;
	Player->clock_origin_ticks = SDL_GetTicks64();
	SDL_CondBroadcast(Player->wakeup);
	SDL_UnlockMutex(Player->mutex);

	if (EventFrame >= f && IsEventPast)
		IsEventPast = false;
#endif
}

//---------------------------------------------------------------------------
tjs_int tTJSNI_VideoOverlay::GetFrame()
{
#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
	if (!Player) return 0;
	SDL_LockMutex(Player->mutex);
	int f = Player->cur_frame;
	SDL_UnlockMutex(Player->mutex);
	return f;
#else
	return 0;
#endif
}

//---------------------------------------------------------------------------
void tTJSNI_VideoOverlay::SetStopFrame(tjs_int f)
{
#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
	if (Player) Player->stop_frame = f;
#endif
}
void tTJSNI_VideoOverlay::SetDefaultStopFrame()
{
#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
	if (Player) Player->stop_frame = -1;
#endif
}
tjs_int tTJSNI_VideoOverlay::GetStopFrame()
{
#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
	return Player ? Player->stop_frame : -1;
#else
	return -1;
#endif
}

//---------------------------------------------------------------------------
tjs_real tTJSNI_VideoOverlay::GetFPS()
{
#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
	return Player ? Player->fps : 0.0;
#else
	return 0.0;
#endif
}

//---------------------------------------------------------------------------
tjs_int tTJSNI_VideoOverlay::GetNumberOfFrame()
{
#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
	if (!Player || Player->fps <= 0.0) return 0;
	return (tjs_int)(Player->fps * Player->total_time / 1000.0);
#else
	return 0;
#endif
}

//---------------------------------------------------------------------------
tjs_int64 tTJSNI_VideoOverlay::GetTotalTime()
{
#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
	if (!Player) return 0;
	// Return in 100-ns TVP units
	return (tjs_int64)(Player->total_time) * 10000LL;
#else
	return 0;
#endif
}

//---------------------------------------------------------------------------
void tTJSNI_VideoOverlay::SetLoop(bool b)
{
	Loop = b;
#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
	if (Player) Player->loop = b;
#endif
}

//---------------------------------------------------------------------------
void tTJSNI_VideoOverlay::SetLayer1(tTJSNI_BaseLayer *l) { Layer1 = l; }
void tTJSNI_VideoOverlay::SetLayer2(tTJSNI_BaseLayer *l) { Layer2 = l; }

//---------------------------------------------------------------------------
void tTJSNI_VideoOverlay::SetMode(tTVPVideoOverlayMode m)
{
#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
	if (!Player) Mode = m; // only allow before open
#else
	Mode = m;
#endif
}

//---------------------------------------------------------------------------
tjs_real tTJSNI_VideoOverlay::GetPlayRate()
{
#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
	return Player ? (tjs_real)Player->play_rate : 1.0;
#else
	return 1.0;
#endif
}

void tTJSNI_VideoOverlay::SetPlayRate(tjs_real r)
{
#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
	if (!Player) return;
	SDL_LockMutex(Player->mutex);
	// Freeze current clock position, then change rate
	if (Player->state == TVPFFmpegPlayer::State::Playing)
	{
		Player->clock_origin_pts +=
			(double)(SDL_GetTicks64() - Player->clock_origin_ticks) / 1000.0 * Player->play_rate;
		Player->clock_origin_ticks = SDL_GetTicks64();
	}
	Player->play_rate = (double)r;
	SDL_UnlockMutex(Player->mutex);
#endif
}

//---------------------------------------------------------------------------
tjs_int tTJSNI_VideoOverlay::GetAudioBalance() { return 0; }
void    tTJSNI_VideoOverlay::SetAudioBalance(tjs_int b) {}  // Not supported in SDL stereo callback

//---------------------------------------------------------------------------
tjs_int tTJSNI_VideoOverlay::GetAudioVolume()
{
#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
	return Player ? Player->volume : 100000;
#else
	return 100000;
#endif
}

void tTJSNI_VideoOverlay::SetAudioVolume(tjs_int v)
{
#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
	if (!Player) return;
	if (v < 0)      v = 0;
	if (v > 100000) v = 100000;
	Player->volume = v;
#endif
}

//---------------------------------------------------------------------------
tjs_uint tTJSNI_VideoOverlay::GetNumberOfAudioStream()
{
#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
	return (Player && Player->aud_stream >= 0) ? 1u : 0u;
#else
	return 0u;
#endif
}

void    tTJSNI_VideoOverlay::SelectAudioStream(tjs_uint n) {}
tjs_int tTJSNI_VideoOverlay::GetEnabledAudioStream()
{
#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
	return (Player && Player->aud_stream >= 0 && !Player->audio_disabled) ? 0 : -1;
#else
	return -1;
#endif
}

void tTJSNI_VideoOverlay::DisableAudioStream()
{
#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
	if (!Player) return;
	Player->audio_disabled = true;
	if (Player->audio_dev != 0)
		SDL_PauseAudioDevice(Player->audio_dev, 1);
#endif
}

//---------------------------------------------------------------------------
tjs_uint tTJSNI_VideoOverlay::GetNumberOfVideoStream()
{
#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
	return (Player && Player->vid_stream >= 0) ? 1u : 0u;
#else
	return 0u;
#endif
}

void    tTJSNI_VideoOverlay::SelectVideoStream(tjs_uint n) {}
tjs_int tTJSNI_VideoOverlay::GetEnabledVideoStream()
{
#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
	return (Player && Player->vid_stream >= 0) ? 0 : -1;
#else
	return -1;
#endif
}

//---------------------------------------------------------------------------
// Mixing / overlay modes — not supported on SDL2; throw for unsupported calls
//---------------------------------------------------------------------------
void     tTJSNI_VideoOverlay::SetMixingLayer(tTJSNI_BaseLayer *l)  { TJS_eTJSError(TJSNotImplemented); }
void     tTJSNI_VideoOverlay::ResetMixingBitmap()                  { TJS_eTJSError(TJSNotImplemented); }
void     tTJSNI_VideoOverlay::SetMixingMovieAlpha(tjs_real a)      { TJS_eTJSError(TJSNotImplemented); }
tjs_real tTJSNI_VideoOverlay::GetMixingMovieAlpha()                { TJS_eTJSError(TJSNotImplemented); return 0.0; }
void     tTJSNI_VideoOverlay::SetMixingMovieBGColor(tjs_uint col)  { TJS_eTJSError(TJSNotImplemented); }
tjs_uint tTJSNI_VideoOverlay::GetMixingMovieBGColor()              { TJS_eTJSError(TJSNotImplemented); return 0; }

//---------------------------------------------------------------------------
// Color adjustment — not supported; return safe defaults
//---------------------------------------------------------------------------
tjs_real tTJSNI_VideoOverlay::GetContrastRangeMin()     { return 0.0; }
tjs_real tTJSNI_VideoOverlay::GetContrastRangeMax()     { return 0.0; }
tjs_real tTJSNI_VideoOverlay::GetContrastDefaultValue() { return 0.0; }
tjs_real tTJSNI_VideoOverlay::GetContrastStepSize()     { return 0.0; }
tjs_real tTJSNI_VideoOverlay::GetContrast()             { return 0.0; }
void     tTJSNI_VideoOverlay::SetContrast(tjs_real v)   {}

tjs_real tTJSNI_VideoOverlay::GetBrightnessRangeMin()     { return 0.0; }
tjs_real tTJSNI_VideoOverlay::GetBrightnessRangeMax()     { return 0.0; }
tjs_real tTJSNI_VideoOverlay::GetBrightnessDefaultValue() { return 0.0; }
tjs_real tTJSNI_VideoOverlay::GetBrightnessStepSize()     { return 0.0; }
tjs_real tTJSNI_VideoOverlay::GetBrightness()             { return 0.0; }
void     tTJSNI_VideoOverlay::SetBrightness(tjs_real v)   {}

tjs_real tTJSNI_VideoOverlay::GetHueRangeMin()     { return 0.0; }
tjs_real tTJSNI_VideoOverlay::GetHueRangeMax()     { return 0.0; }
tjs_real tTJSNI_VideoOverlay::GetHueDefaultValue() { return 0.0; }
tjs_real tTJSNI_VideoOverlay::GetHueStepSize()     { return 0.0; }
tjs_real tTJSNI_VideoOverlay::GetHue()             { return 0.0; }
void     tTJSNI_VideoOverlay::SetHue(tjs_real v)   {}

tjs_real tTJSNI_VideoOverlay::GetSaturationRangeMin()     { return 0.0; }
tjs_real tTJSNI_VideoOverlay::GetSaturationRangeMax()     { return 0.0; }
tjs_real tTJSNI_VideoOverlay::GetSaturationDefaultValue() { return 0.0; }
tjs_real tTJSNI_VideoOverlay::GetSaturationStepSize()     { return 0.0; }
tjs_real tTJSNI_VideoOverlay::GetSaturation()             { return 0.0; }
void     tTJSNI_VideoOverlay::SetSaturation(tjs_real v)   {}

//---------------------------------------------------------------------------
tjs_int tTJSNI_VideoOverlay::GetOriginalWidth()
{
#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
	return Player ? Player->frame_width : 0;
#else
	return 0;
#endif
}

tjs_int tTJSNI_VideoOverlay::GetOriginalHeight()
{
#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
	return Player ? Player->frame_height : 0;
#else
	return 0;
#endif
}

//---------------------------------------------------------------------------
void tTJSNI_VideoOverlay::SetRectOffset(tjs_int ofsx, tjs_int ofsy) {}

//---------------------------------------------------------------------------
// WndProc — invoked on the main thread by the NativeEventQueue mechanism
//---------------------------------------------------------------------------
void tTJSNI_VideoOverlay::WndProc(NativeEvent &ev)
{
#ifdef KRKRSDL2_ENABLE_VIDEOOVERLAY
	if (!Player) return;

	switch (ev.Message)
	{
	case KRKRSDL2_VO_EV_FRAME_UPDATE:
		DeliverVideoFrame();
		break;

	case KRKRSDL2_VO_EV_ENDED:
		if (Status == tTVPVideoOverlayStatus::Play)
		{
			if (Loop)
			{
				// Seek back to start on the decode thread and keep playing
				SDL_LockMutex(Player->mutex);
				Player->seek_requested = true;
				Player->seek_target_ms = 0;
				Player->cur_frame      = 0;
				Player->clock_origin_pts   = 0.0;
				Player->clock_origin_ticks = SDL_GetTicks64();
				SDL_CondBroadcast(Player->wakeup);
				SDL_UnlockMutex(Player->mutex);

				FirePeriodEvent(perLoop);
			}
			else
			{
				// Natural end: stop
				SDL_LockMutex(Player->mutex);
				Player->state = TVPFFmpegPlayer::State::Stopped;
				SDL_CondBroadcast(Player->wakeup);
				SDL_UnlockMutex(Player->mutex);

				if (Player->audio_dev != 0)
					SDL_PauseAudioDevice(Player->audio_dev, 1);

				SetStatusAsync(tTVPVideoOverlayStatus::Stop);
			}
		}
		break;

	default:
		EventQueue.HandlerDefault(ev);
		break;
	}
#else
	EventQueue.HandlerDefault(ev);
#endif
}

//---------------------------------------------------------------------------
void tTJSNI_VideoOverlay::ClearWndProcMessages() {}

//---------------------------------------------------------------------------
// tTJSNC_VideoOverlay
//---------------------------------------------------------------------------
tTJSNativeInstance *tTJSNC_VideoOverlay::CreateNativeInstance()
{
	return new tTJSNI_VideoOverlay();
}

tTJSNativeClass *TVPCreateNativeClass_VideoOverlay()
{
	return new tTJSNC_VideoOverlay();
}
