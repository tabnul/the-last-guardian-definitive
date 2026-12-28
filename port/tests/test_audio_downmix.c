/* 7.1 to stereo fold (src/runtime_audio.c). */
#define _GNU_SOURCE
#include <assert.h>
#include <math.h>
#include "../src/runtime_audio.c"

uintptr_t runtime_lookup(const RuntimeExport *table, size_t count, const char *name) {
    (void)table; (void)count; (void)name;
    return 0;
}
void tlggpu_audio_settings(TlgGpuAudioSettings *s) { memset(s,0,sizeof(*s)); }
static int muted;
int tlggpu_audio_muted(void) { return muted; }
const char *runtime_file_user_dir(void) { return ""; }

static int near(float a, float b) { return fabsf(a-b)<1e-3f; }

/* One float frame in SDL order (FL FR C LFE BL BR SL SR) folded to stereo. */
static void fold_one(const float in[8], float out[2]) {
    unsigned char buf[8*4];
    memcpy(buf,in,sizeof(buf));
    Port port={0}; port.limiter_gain=1.0f;
    assert(downmix_stereo(&port,buf,1,1)==2*4);
    memcpy(out,buf,2*4);
}

int main(void) {
    float lr[2];
    /* Front channels pass at full level (SDL kept only ~0.21 of them). */
    fold_one((const float[8]){0.5f,0,0,0,0,0,0,0},lr); assert(near(lr[0],0.5f) && near(lr[1],0));
    fold_one((const float[8]){0,0.5f,0,0,0,0,0,0},lr); assert(near(lr[0],0) && near(lr[1],0.5f));
    /* Center and surrounds at -3 dB; LFE dropped. */
    fold_one((const float[8]){0,0,0.5f,0,0,0,0,0},lr); assert(near(lr[0],0.35355f) && near(lr[1],0.35355f));
    fold_one((const float[8]){0,0,0,1,0,0,0,0},lr); assert(near(lr[0],0) && near(lr[1],0));
    fold_one((const float[8]){0,0,0,0,0.5f,0,0.5f,0},lr); assert(near(lr[0],0.70711f) && near(lr[1],0));
    /* A loud mix is clamped instead of going past full scale. */
    fold_one((const float[8]){1,-1,1,0,1,-1,1,-1},lr); assert(lr[0]==1.0f && lr[1]==-1.0f);

    /* s16 frames, several in one buffer folded in place. */
    int16_t s[2*8]={16384,0,0,0,0,0,0,0, 32767,32767,32767,0,32767,32767,32767,32767};
    Port port={0}; port.limiter_gain=1.0f;
    assert(downmix_stereo(&port,(unsigned char *)s,2,0)==2*2*2);
    assert(s[0]==16383 && s[1]==0);
    assert(s[2]==32767 && s[3]==32767);

    /* Limiter (SotC 0b34719): a long loud mix settles at the 0.8 level instead of sitting clamped at
     * full scale, then comes back up once the sound is quiet again. */
    Port loud={0}; loud.limiter_gain=1.0f;
    static float frames[4800*8];
    for (int f=0;f<4800;++f) { const float in[8]={1,-1,1,0,1,-1,1,-1}; memcpy(&frames[f*8],in,sizeof(in)); }
    downmix_stereo(&loud,(unsigned char *)frames,4800,1);
    assert(fabsf(frames[4799*2])<0.81f && fabsf(frames[4799*2])>0.79f);
    static float quiet[48000*8];
    for (int f=0;f<48000;++f) quiet[f*8]=0.1f;
    downmix_stereo(&loud,(unsigned char *)quiet,48000,1);
    assert(loud.limiter_gain>0.95f); /* back up over ~1 s */

    /* Mute game sound: the same buffers go out on the same path, as silence, and back live. */
    SDL_AudioSpec spec={SDL_AUDIO_F32,2,48000};
    Port *out=&ports[0];
    out->used=1; out->channels=2; out->is_float=1; out->sample_bytes=4; out->frames=256; out->limiter_gain=1.0f;
    for (int c=0;c<8;++c) out->volume[c]=VOLUME_0DB;
    pthread_mutex_init(&out->lock,NULL);
    out->stream=SDL_CreateAudioStream(&spec,&spec);
    assert(out->stream);
    static float tone[256*2], got[256*2*8];
    for (int i=0;i<256*2;++i) tone[i]=0.5f;
    for (int pass=0;pass<3;++pass) {
        muted=pass==1;
        assert(output_port(0x20000000,tone,0)==256*2);
        int bytes=SDL_GetAudioStreamData(out->stream,got,(int)sizeof(got));
        assert(bytes>=(int)sizeof(tone));
        assert(near(got[bytes/4-1],muted ? 0.0f : 0.5f));
    }
    SDL_DestroyAudioStream(out->stream);
    puts("audio downmix ok");
    return 0;
}
