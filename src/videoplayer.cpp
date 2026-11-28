#define PL_MPEG_IMPLEMENTATION
#include "pl_mpeg.h"

#include "videoplayer.h"
#include "w_wad.h"
#include "s_sound.h"
#include "i_system.h"
#include "i_video.h"
#include "i_music.h"
#include "d_event.h"
#include "v_video.h"
#include "textures/textures.h"
#include "tarray.h"

class FVideoFrameTexture : public FTexture
{
public:
    TArray<uint8_t> Pixels;

    FVideoFrameTexture(int w, int h)
    {
        Width = w;
        Height = h;
        WidthBits = 0;
        HeightBits = 0;
        while ((1 << WidthBits) < Width) WidthBits++;
        while ((1 << HeightBits) < Height) HeightBits++;
        WidthMask = (1 << WidthBits) - 1;
        Pixels.Resize(Width * Height * 4);
        memset(&Pixels, 0, Pixels.Size());
        bHasCanvas = true;
    }

    const uint8_t *GetColumn(unsigned int column, const Span **spans_out) override { return nullptr; }
    const uint8_t *GetPixels() override { return &Pixels; }
    int CopyTrueColorPixels(FBitmap *bmp, int x, int y, int rotate, FCopyInfo *inf) override
    {
        bmp->CopyPixelData(x, y, &Pixels, Width, Height, 4, Width * 4, 0, CF_BGRA);
        return 0;
    }
    bool CheckModified() override { return true; }
};

struct FVideoAudioState
{
    TArray<float> RingBuffer;
    size_t ReadPos = 0;
    size_t WritePos = 0;
    bool Ended = false;

    FVideoAudioState()
    {
        RingBuffer.Resize(44100 * 4);
    }

    void PushSamples(const float *interleaved, size_t count)
    {
        size_t cap = RingBuffer.Size();
        for (size_t i = 0; i < count; ++i)
        {
            size_t next = (WritePos + 1) % cap;
            if (next != ReadPos)
            {
                RingBuffer[WritePos] = interleaved[i];
                WritePos = next;
            }
        }
    }

    bool FillStream(SoundStream *stream, void *buff, int len, void *userdata)
    {
        float *out = (float *)buff;
        int samplesNeeded = len / sizeof(float);
        size_t cap = RingBuffer.Size();

        for (int i = 0; i < samplesNeeded; ++i)
        {
            if (ReadPos != WritePos)
            {
                out[i] = RingBuffer[ReadPos];
                ReadPos = (ReadPos + 1) % cap;
            }
            else
            {
                out[i] = 0.0f;
            }
        }
        return !Ended;
    }
};

static void OnVideoAudioDecoded(plm_t *plm, plm_samples_t *samples, void *user)
{
    FVideoAudioState *audio = (FVideoAudioState *)user;
    if (audio && samples)
    {
        audio->PushSamples(samples->interleaved, samples->count * 2);
    }
}

void PlayMapCutscene(const FCutsceneInfo &cutscene)
{
    if (!cutscene.IsValid())
        return;

    int lump = Wads.CheckNumForFullName(cutscene.Video.GetChars());
    if (lump < 0)
    {
        Printf("Cutscene video '%s' not found.\n", cutscene.Video.GetChars());
        return;
    }

    FMemLump memLump = Wads.ReadLump(lump);
    plm_t *plm = plm_create_with_memory((uint8_t *)memLump.GetMem(), memLump.GetSize(), 0);
    if (!plm)
    {
        Printf("Failed to decode MPEG-1 video '%s'.\n", cutscene.Video.GetChars());
        return;
    }

    int width = plm_get_width(plm);
    int height = plm_get_height(plm);
    double framerate = (cutscene.FPS > 0) ? (double)cutscene.FPS : plm_get_framerate(plm);
    if (framerate <= 0.0)
        framerate = 30.0;

    FVideoAudioState audioState;
    SoundStream *audioStream = nullptr;
    if (plm_get_num_audio_streams(plm) > 0)
    {
        int sampleRate = plm_get_samplerate(plm);
        plm_set_audio_enabled(plm, 1);
        plm_set_audio_stream(plm, 0);
        plm_set_audio_decode_callback(plm, OnVideoAudioDecoded, &audioState);

        if (GSnd != nullptr)
        {
            audioStream = GSnd->CreateStream(
                [](SoundStream *s, void *b, int l, void *u) { return ((FVideoAudioState *)u)->FillStream(s, b, l, u); },
                4096 * sizeof(float), SoundStream::Float | SoundStream::Stereo, sampleRate, &audioState);
            if (audioStream)
                audioStream->Play(false, 1.0f);
        }
    }
    else
    {
        plm_set_audio_enabled(plm, 0);
    }

    FVideoFrameTexture videoTex(width, height);
    TArray<uint8_t> rgbTemp;
    rgbTemp.Resize(width * height * 3);

    double frameDuration = 1.0 / framerate;
    uint64_t lastTime = I_msTime();
    double accumulator = 0.0;
    bool skipped = false;

    while (!plm_has_ended(plm) && !skipped)
    {
        I_GetEvent();
        event_t *ev;
        while ((ev = D_PopEvent()) != nullptr)
        {
            if (ev->type == EV_KeyDown && (ev->data1 == KEY_ESCAPE || ev->data1 == KEY_ENTER || ev->data1 == KEY_SPACE))
            {
                skipped = true;
            }
        }

        uint64_t now = I_msTime();
        double dt = (now - lastTime) / 1000.0;
        lastTime = now;
        accumulator += dt;

        if (accumulator >= frameDuration)
        {
            accumulator -= frameDuration;

            if (audioStream)
                plm_decode(plm, frameDuration);

            plm_frame_t *frame = plm_decode_video(plm);
            if (!frame)
                break;

            plm_frame_to_rgb(frame, &rgbTemp, width * 3);

            int totalPixels = width * height;
            for (int i = 0; i < totalPixels; ++i)
            {
                videoTex.Pixels[i * 4 + 0] = rgbTemp[i * 3 + 2];
                videoTex.Pixels[i * 4 + 1] = rgbTemp[i * 3 + 1];
                videoTex.Pixels[i * 4 + 2] = rgbTemp[i * 3 + 0];
                videoTex.Pixels[i * 4 + 3] = 255;                
            }
            videoTex.Unload();
        }

        screen->BeginFrame();
        screen->DrawTexture(&videoTex, 0, 0, DTA_Fullscreen, true, TAG_DONE);
        screen->EndFrame();
        screen->Update();
        I_Sleep(1);
    }

    audioState.Ended = true;
    if (audioStream)
    {
        audioStream->Stop();
        delete audioStream;
    }
    plm_destroy(plm);
}
