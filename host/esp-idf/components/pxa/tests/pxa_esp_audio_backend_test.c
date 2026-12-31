#include "pxa_test_platform.h"
#include <string.h>
#define ESP_PLATFORM 1
#define PXA_HAS_ENCODED_AUDIO 1
#include "../src/services/pxa_esp_audio.c"

static unsigned depth, locked, played, stopped, paused, resumed;
static unsigned sound_plays;
static uint64_t music_session;
static unsigned music_plays, music_closes;
static bool music_initially_paused;
static pxa_audio_playback_event_t music_event;
static unsigned encoded_wakes;
void pxa_esp_encoded_audio_writable(void) {
    assert(!locked);
    ++encoded_wakes;
}
void pxa_esp_encoded_audio_detach(uint64_t session) { (void)session; }
int32_t pxa_esp_encoded_audio_io(void *context, uint64_t session,
    const pxa_audio_format_t *format, uint32_t op, uint8_t *data,
    size_t bytes, pxa_audio_submit_fn submit_callback) {
    (void)context; (void)session; (void)format; (void)op;
    (void)data; (void)bytes; (void)submit_callback;
    return PXA_STATUS_UNSUPPORTED;
}
static int reject, fail_alloc, fail_task;
static int16_t rendered[PXA_AUDIO_MIXER_FRAME];
void test_log(const char *tag, const char *format, ...) { (void)tag; (void)format; }
void test_enter(void) { assert(depth++ == 0); }
void test_leave(void) { assert(depth-- == 1); }
SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t *s) { return s; }
int xSemaphoreTake(SemaphoreHandle_t s, uint32_t t) {
    (void)s; (void)t; assert(!depth && !locked); locked = 1; return 1;
}
int xSemaphoreGive(SemaphoreHandle_t s) { (void)s; assert(locked); locked = 0; return 1; }
void *heap_caps_calloc(size_t n, size_t size, unsigned caps) {
    (void)caps; return fail_alloc ? NULL : calloc(n, size);
}
void heap_caps_free(void *p) { free(p); }
int xTaskCreateWithCaps(void (*fn)(void *), const char *name, unsigned stack,
    void *context, unsigned priority, TaskHandle_t *task, unsigned caps) {
    (void)fn; (void)name; (void)stack; (void)priority; (void)caps;
    if (fail_task) return 0;
    *task = context; return pdPASS;
}
void vTaskDeleteWithCaps(TaskHandle_t task) { assert(task == &g_audio); }
void xTaskNotifyGive(TaskHandle_t task) { assert(task && locked); }
uint32_t ulTaskNotifyTake(int clear, TickType_t wait) { (void)clear; (void)wait; return 0; }
TickType_t xTaskGetTickCount(void) { return 0; }
void vTaskDelayUntil(TickType_t *a, TickType_t b) { (void)a; (void)b; }
static pxa_memory_budget_t audio_budget;
static pxa_memory_allocator_t audio_allocator;
static void *budget_allocate(void *c, size_t bytes) { (void)c; return fail_alloc ? NULL : malloc(bytes); }
static void budget_free(void *c, void *ptr) { (void)c; free(ptr); }
pxa_status_t pxa_esp_resource_memory_initialize(void) {
    if (audio_allocator.budget) return PXA_STATUS_OK;
    pxa_memory_budget_config_t config = {0};
    config.limit[PXA_MEMORY_EXTERNAL] = sizeof(pxa_audio_mixer_t)+8192;
    pxa_status_t status = pxa_memory_budget_init(&audio_budget, &config);
    pxa_memory_owner_t owner; const size_t limits[2] = {0, sizeof(pxa_audio_mixer_t)+8192};
    if (!status) status = pxa_memory_owner_open(&audio_budget, limits, &owner);
    if (!status) audio_allocator = (pxa_memory_allocator_t){&audio_budget, owner,
        PXA_MEMORY_EXTERNAL, PXA_MEMORY_AUDIO, NULL, budget_allocate, budget_free};
    return status;
}
const pxa_memory_allocator_t *pxa_esp_device_resource_allocator(unsigned cls, unsigned kind) {
    assert(cls == PXA_MEMORY_EXTERNAL && kind == PXA_MEMORY_AUDIO);
    return &audio_allocator;
}
static unsigned device_wakes;
static void device_wake(void *c) { assert(c == &device_wakes && !locked); ++device_wakes; }
static bool submit(void *context, uint8_t voice, const int16_t *pcm, size_t n) {
    (void)context; assert(!depth && voice == 0 && n == 320);
    if (reject) return false;
    memcpy(rendered, pcm, n * 2); ++played; return true;
}
static void flush(void *context, uint8_t voice) { (void)context; (void)voice; }
static bool asset_play(void *context, uint8_t voice, const char *path, bool loop, int16_t gain) {
    (void)context; (void)voice; (void)loop; (void)gain;
    assert(strcmp(path, "/pkg/assets/test.ogg") == 0); return true;
}
static bool asset_control(void *context, uint8_t voice, uint8_t action, int16_t gain) {
    (void)context; (void)voice; (void)gain;
    stopped += action == PXA_AUDIO_ASSET_STOP;
    paused += action == PXA_AUDIO_ASSET_PAUSE;
    resumed += action == PXA_AUDIO_ASSET_RESUME;
    return true;
}
static void *sound_allocate(void *c, size_t n) { (void)c; assert(!locked && !depth); return malloc(n); }
static void sound_free(void *c, void *p) { (void)c; assert(!locked && !depth); free(p); }
static bool sound_play(void *c, uint8_t voice, pxa_asset_object_t *sound, int16_t gain) {
    (void)c; assert(!locked && !depth && voice == 1 && gain == -6*256);
    pxa_asset_object_view_t view;
    pxa_asset_object_view(sound, &view);
    assert(view.kind == PXA_ASSET_AUDIO && view.bytes == 160 && view.data[0] == 173);
    if (reject) return false;
    ++sound_plays;
    return true;
}
static bool sound_track_play(void *c,uint8_t voice,pxa_asset_object_t *asset,
    const pxa_audio_sound_options_t *options) {
    assert(options->track==2 && options->loop==1);
    return sound_play(c,voice,asset,options->gain_db_q8);
}
static bool sound_track_control(void *c,uint8_t voice,const pxa_audio_sound_control_t *control) {
    (void)c;assert(!locked && !depth && voice==1 && control->track==2);
    return true;
}
static pxa_status_t music_play(void *ctx, uint8_t voice, uint64_t session,
    const char *path, bool loop, int16_t gain, bool initial_pause, uint64_t *instance) {
    assert(ctx == &music_event && !locked && !depth && voice == 1);
    assert(session == music_session && loop && gain == -6*256);
    assert(!strcmp(path,"/pkg/assets/test.ogg"));
    *instance=0;
    if (reject) return PXA_STATUS_WOULD_BLOCK;
    music_initially_paused=initial_pause; ++music_plays;
    *instance=UINT64_C(0x1234567800000001);
    music_event=(pxa_audio_playback_event_t){.instance=*instance,
        .provider_session=session,.state=PXA_AUDIO_PLAYBACK_READY,.status=PXA_STATUS_OK};
    return PXA_STATUS_OK;
}
static pxa_status_t music_peek(void *ctx, pxa_audio_playback_event_t *event);
static pxa_status_t music_consume(void *ctx, const pxa_audio_playback_event_t *event);
static void music_close(void *ctx, uint64_t session);
static bool slot_music_paused, slot_sound_paused;
static bool tracked_control(void *context, uint8_t voice, uint8_t action, int16_t gain) {
    (void)context; (void)gain; assert(voice == 1);
    if (action == PXA_AUDIO_ASSET_PAUSE) slot_music_paused = slot_sound_paused = true;
    if (action == PXA_AUDIO_ASSET_RESUME) slot_music_paused = slot_sound_paused = false;
    return true;
}
static bool tracked_music_control(void *context, uint8_t voice, uint8_t action, int16_t gain) {
    (void)gain; assert(context == &music_event && !locked && !depth && voice == 1);
    if (action == PXA_AUDIO_ASSET_PAUSE) slot_music_paused = true;
    if (action == PXA_AUDIO_ASSET_RESUME) slot_music_paused = false;
    return true;
}
static bool tracked_sound(void *context, uint8_t voice, pxa_asset_object_t *sound,
    const pxa_audio_sound_options_t *options) {
    (void)context; (void)sound; (void)options; assert(voice == 1);
    slot_sound_paused = false; return true;
}
/* What the guest paused stays paused after a trip to the background, and
 * nothing keeps playing there. */
static void check_guest_pause(pxa_audio_backend_t *b, uint64_t session,
    const pxa_audio_asset_t *asset, pxa_asset_object_t *sound) {
    const pxa_audio_asset_control_t pause = {0, PXA_AUDIO_ASSET_PAUSE}, resume = {0, PXA_AUDIO_ASSET_RESUME};
    const pxa_audio_sound_options_t options = {-6*256, 2, 1};
    uint64_t instance;
    pxa_esp_audio_set_asset_sink(asset_play, tracked_control, NULL);
    pxa_esp_audio_set_sound_track_sink(tracked_sound, sound_track_control, NULL);
    pxa_host_audio_music_sink_t music = {.context=&music_event, .play=music_play, .peek=music_peek,
        .consume=music_consume, .close=music_close, .control=tracked_music_control};
    pxa_esp_audio_set_music_sink(&music);
    for (unsigned scenario = 0; scenario < 4; ++scenario) {
        assert(!b->play_music(b->context, session, asset, &instance));
        assert(!b->control_asset(b->context, session, &resume));
        bool music_paused = true, sound_paused = false;
        if (scenario == 0) assert(!b->control_music(b->context, session, &pause));
        else assert(!b->control_asset(b->context, session, &pause));
        if (scenario == 1) assert(!b->play_sound_ex(b->context, session, sound, &options));
        if (scenario == 2) sound_paused = true;
        if (scenario == 3) {
            assert(!b->control_music(b->context, session, &resume));
            music_paused = false; sound_paused = true;
        }
        for (unsigned trip = 0; trip < 2; ++trip) {
            assert(slot_music_paused == music_paused && slot_sound_paused == sound_paused);
            pxa_esp_audio_set_suspended(true);
            assert(slot_music_paused && slot_sound_paused);
            pxa_esp_audio_set_suspended(false);
        }
        assert(slot_music_paused == music_paused);
    }
    pxa_esp_audio_set_asset_sink(asset_play, asset_control, NULL);
    pxa_esp_audio_set_sound_track_sink(sound_track_play, sound_track_control, NULL);
    pxa_esp_audio_set_music_sink(NULL);
}
static pxa_status_t music_peek(void *ctx, pxa_audio_playback_event_t *event) {
    assert(ctx == &music_event && !locked && !depth);
    if (!music_event.instance) return PXA_STATUS_NOT_FOUND;
    *event=music_event; return PXA_STATUS_OK;
}
static pxa_status_t music_consume(void *ctx, const pxa_audio_playback_event_t *event) {
    assert(ctx == &music_event && !locked && !depth);
    assert(event->instance==music_event.instance && event->provider_session==music_session);
    music_event.instance=0; return PXA_STATUS_OK;
}
static void music_close(void *ctx, uint64_t session) {
    assert(ctx == &music_event && !locked && !depth);
    if (session==music_session) { ++music_closes; music_event.instance=0; }
}
static pxa_audio_mixer_t mixer_snapshot(void) {
    pxa_audio_mixer_t result = {0};
    for (unsigned i = 0; i < PXA_AUDIO_MIXER_VOICES; ++i)
        if (g_audio.voices[i]) result.voices[i] = *g_audio.voices[i];
    return result;
}
static void assert_mixer_matches(const pxa_audio_mixer_t *expected) {
    pxa_audio_mixer_t actual = mixer_snapshot();
    assert(!memcmp(expected, &actual, sizeof(actual)));
}
static void assert_voice_storage(unsigned voices) {
    pxa_esp_audio_snapshot_t stats;
    pxa_esp_audio_snapshot(&stats);
    assert(stats.active_sessions == voices);
    assert(stats.queue_storage_bytes == voices * sizeof(pxa_audio_mixer_voice_t));
    pxa_memory_stats_t budget;
    assert(!pxa_memory_budget_stats(&audio_budget, audio_allocator.owner, &budget));
    assert(budget.charged[PXA_MEMORY_EXTERNAL] == voices * pxa_memory_allocation_bytes(sizeof(pxa_audio_mixer_voice_t)));
}
int main(void) {
    pxa_audio_backend_t b;
    pxa_audio_format_t f;
    pxa_audio_graph_t g = {.route = PXA_AUDIO_ROUTE_SPEAKER};
    pxa_audio_state_t state;
    uint64_t a, c, d, exhausted;
    uint8_t pcm[640];
    for (unsigned i = 0; i < 320; ++i) { pcm[2*i] = 0xe8; pcm[2*i+1] = 3; }
    pxa_esp_audio_backend(&b);
    pxa_esp_audio_set_sink(submit, flush, NULL);
    fail_task = 1;
    assert(b.open(b.context, 1, &f, &a) == PXA_STATUS_RESOURCE_LIMIT);
    assert(!g_audio.initialized); fail_task = 0;
    assert(pxa_esp_audio_initialize());
    assert_voice_storage(0);
    fail_alloc = 1;
    assert(b.open(b.context, 1, &f, &a) == PXA_STATUS_RESOURCE_LIMIT);
    assert_voice_storage(0);
    fail_alloc = 0;
    assert(b.open(b.context, 1, &f, &a) == PXA_STATUS_OK);
    assert_voice_storage(1);
    fail_alloc = 1;
    assert(b.open(b.context, 1, &f, &c) == PXA_STATUS_RESOURCE_LIMIT);
    assert_voice_storage(1);
    fail_alloc = 0;
    assert(b.open(b.context, 1, &f, &c) == PXA_STATUS_OK && a != c);
    assert(b.open(b.context, 1, &f, &d) == PXA_STATUS_OK);
    assert_voice_storage(3);
    assert(b.open(b.context, 1, &f, &exhausted) == PXA_STATUS_RESOURCE_LIMIT);
    assert(b.submit(b.context, a, pcm, sizeof(pcm)) == PXA_STATUS_BAD_STATE);
    assert(b.commit(b.context, a, &g) == PXA_STATUS_OK);
    assert(b.commit(b.context, c, &g) == PXA_STATUS_OK);
    assert(b.submit(b.context, a, pcm, sizeof(pcm)) == PXA_STATUS_OK);
    assert(b.submit(b.context, c, pcm, sizeof(pcm)) == PXA_STATUS_OK);
    reject = 1; audio_output_tick(&g_audio);
    assert(b.query(b.context, a, &state) == PXA_STATUS_OK);
    assert(state.accepted_samples == 0 && state.queued_samples == 320);
    reject = 0; audio_output_tick(&g_audio);
    assert(played == 1 && rendered[100] == 2000);
    assert(b.query(b.context, a, &state) == PXA_STATUS_OK);
    assert(state.accepted_samples == 320 && state.queued_samples == 0);
    for (unsigned i = 0; i < 4; ++i)
        assert(b.submit(b.context, a, pcm, sizeof(pcm)) == PXA_STATUS_OK);
    assert(b.submit(b.context, a, pcm, sizeof(pcm)) == PXA_STATUS_WOULD_BLOCK);
    assert(b.flush(b.context, a) == PXA_STATUS_OK); /* must work while full */
    assert(b.submit(b.context, c, pcm, sizeof(pcm)) == PXA_STATUS_OK);
    b.close(b.context, a); audio_output_tick(&g_audio);
    assert(rendered[100] == 1000); /* closing another voice cannot erase c */
    pxa_audio_tone_t tone = {.frequency_hz=440, .duration_ms=1000,
        .gain_db_q8=-6*256, .attack_ms=5, .release_ms=10};
    assert(b.play_tone(b.context, c, &tone) == PXA_STATUS_OK);
    audio_output_tick(&g_audio);
    assert(b.query(b.context, c, &state) == PXA_STATUS_OK && state.queued_samples == 15680);
    pxa_esp_audio_set_suspended(true);
    for (unsigned i = 0; i < 5; ++i) audio_output_tick(&g_audio);
    assert(b.query(b.context, c, &state) == PXA_STATUS_OK && state.queued_samples == 15680);
    pxa_esp_audio_set_suspended(false);
    for (unsigned i = 0; i < 49; ++i) audio_output_tick(&g_audio);
    assert(b.query(b.context, c, &state) == PXA_STATUS_OK && state.queued_samples == 0);
    assert(state.accepted_samples == 16640);
    for (unsigned pass = 0; pass < 2; ++pass) {
        for (unsigned packet = 0; packet < 4; ++packet)
            assert(submit_encoded_pcm(&g_audio, c, pcm, sizeof(pcm)) == PXA_STATUS_OK);
        assert(submit_encoded_pcm(&g_audio, c, pcm, sizeof(pcm)) == PXA_STATUS_WOULD_BLOCK);
        reject = 1;
        audio_output_tick(&g_audio);
        assert(encoded_wakes == pass); /* A rejected physical write rolls back the mixer. */
        reject = 0;
        while (g_audio.voices[1]->count) {
            if (pass) pxa_esp_audio_render(rendered, PXA_AUDIO_MIXER_FRAME);
            else audio_output_tick(&g_audio);
        }
        assert(encoded_wakes == pass + 1 && !g_audio.encoded_wait_slot);
    }
    /* Rejected physical output must preserve all parallel layer samples. */
    pxa_audio_tone_t layers[2] = {tone, tone};
    layers[0].waveform = PXA_AUDIO_TONE_NOISE;
    layers[1].delay_ms = 10;
    assert(b.play_effect(b.context, c, layers, 2, 0) == PXA_STATUS_OK);
    pxa_audio_mixer_t checkpoint = mixer_snapshot();
    int16_t expected[PXA_AUDIO_MIXER_FRAME];
    pxa_audio_mixer_render(&checkpoint, expected, PXA_AUDIO_MIXER_FRAME);
    reject = 1; audio_output_tick(&g_audio);
    assert(b.query(b.context, c, &state) == PXA_STATUS_OK && state.queued_samples == 16160);
    reject = 0; audio_output_tick(&g_audio);
    assert(!memcmp(expected, rendered, sizeof(expected)));
    assert(b.stop_effect(b.context, c, 0) == PXA_STATUS_OK);
    assert(b.query(b.context, c, &state) == PXA_STATUS_OK && !state.queued_samples);
    pxa_esp_audio_set_asset_sink(asset_play, asset_control, NULL);
    static const uint8_t path[] = "assets/test.ogg";
    pxa_package_file_t file = {{path, sizeof(path)-1}, 1234, NULL};
    pxa_package_manifest_t manifest = {.files=&file, .file_count=1};
    assert(pxa_esp_audio_bind_package(&manifest, "/pkg"));
    pxa_audio_asset_t asset = {path, sizeof(path)-1, -6*256, 1};
    assert(b.play_asset(b.context, c, &asset) == PXA_STATUS_OK);
    pxa_esp_audio_set_suspended(true); assert(paused == 1);
    pxa_esp_audio_set_suspended(false); assert(resumed == 1);
    pxa_audio_asset_control_t control = {0, PXA_AUDIO_ASSET_PAUSE};
    assert(b.control_asset(b.context, c, &control) == PXA_STATUS_OK);
    pxa_esp_audio_set_suspended(true); pxa_esp_audio_set_suspended(false);
    assert(resumed == 1); /* guest pause survives focus round trip */
    pxa_asset_info_t sound_info = {0};
    sound_info.kind = PXA_ASSET_AUDIO;
    sound_info.encoding = PXA_ASSET_ENCODING_PCM_U8_16K_MONO;
    sound_info.stored_bytes = sound_info.decoded_bytes = 160;
    pxa_asset_object_t *sound; uint8_t *sound_data;
    assert(!pxa_asset_object_create(&sound_info, sound_allocate, sound_free, NULL, &sound, &sound_data));
    memset(sound_data, 173, 160);
    assert(b.play_sound(b.context,c,sound,-6*256) == PXA_STATUS_UNSUPPORTED);
    pxa_esp_audio_set_sound_sink(sound_play, NULL);
    assert(b.play_sound(b.context,d,sound,-6*256) == PXA_STATUS_BAD_STATE);
    assert(b.play_sound(b.context,a,sound,-6*256) == PXA_STATUS_NOT_FOUND);
    reject = 1;
    assert(b.play_sound(b.context,c,sound,-6*256) == PXA_STATUS_WOULD_BLOCK);
    assert(!sound_plays); reject = 0;
    assert(!b.play_sound(b.context,c,sound,-6*256) && sound_plays == 1);
    unsigned before_pause = paused, before_resume = resumed;
    pxa_esp_audio_set_suspended(true);
    assert(paused == before_pause + 1);
    assert(!b.play_sound(b.context,c,sound,-6*256) && sound_plays == 2);
    assert(paused == before_pause + 2);
    pxa_esp_audio_set_suspended(false);
    assert(resumed == before_resume + 1);
    pxa_audio_sound_options_t tracked={-6*256,2,1};
    pxa_audio_sound_control_t stop_track={0,2,PXA_AUDIO_ASSET_STOP};
    assert(b.play_sound_ex(b.context,c,sound,&tracked)==PXA_STATUS_UNSUPPORTED);
    pxa_esp_audio_set_sound_track_sink(sound_track_play,sound_track_control,NULL);
    assert(!b.play_sound_ex(b.context,c,sound,&tracked));
    assert(!b.control_sound(b.context,c,&stop_track));
    pxa_esp_audio_set_suspended(true);
    assert(b.play_sound_ex(b.context,c,sound,&tracked)==PXA_STATUS_UNAVAILABLE);
    pxa_esp_audio_set_suspended(false);
    music_session=c;music_plays=0;
    check_guest_pause(&b,c,&asset,sound);
    music_plays=0;music_event.instance=0;
    pxa_asset_object_release(sound);
    uint64_t instance=99;
    assert(b.play_music(b.context,c,&asset,&instance)==PXA_STATUS_UNSUPPORTED && !instance);
    music_session=c;
    pxa_host_audio_music_sink_t music={.context=&music_event,.play=music_play,
        .peek=music_peek,.consume=music_consume,.close=music_close};
    pxa_esp_audio_set_music_sink(&music);
    assert(b.play_music(b.context,a,&asset,&instance)==PXA_STATUS_NOT_FOUND && !instance);
    assert(b.play_music(b.context,d,&asset,&instance)==PXA_STATUS_BAD_STATE && !instance);
    pxa_esp_audio_set_suspended(true);
    assert(!b.play_music(b.context,c,&asset,&instance));
    assert(instance==UINT64_C(0x1234567800000001) && music_plays==1 && music_initially_paused);
    pxa_audio_playback_event_t event;
    assert(!b.playback_peek(b.context,&event) && event.instance==instance && event.provider_session==c);
    reject=1;
    assert(b.play_music(b.context,c,&asset,&instance)==PXA_STATUS_WOULD_BLOCK && !instance);
    assert(music_plays==1 && g_audio.slots[1].asset_active);
    reject=0;
    assert(!b.playback_consume(b.context,&event));
    assert(b.playback_peek(b.context,&event)==PXA_STATUS_NOT_FOUND);
    pxa_esp_audio_set_suspended(false);
    assert(!b.play_music(b.context,c,&asset,&instance) && !music_initially_paused);
    static const uint8_t old_pcm[] = "assets/test.pcm";
    asset.path = old_pcm; asset.path_size = sizeof(old_pcm)-1;
    assert(b.play_asset(b.context,c,&asset) == PXA_STATUS_UNSUPPORTED);
    b.close(b.context, c); b.close(b.context, d); assert(stopped >= 1);
    assert(music_closes==1 && b.playback_peek(b.context,&event)==PXA_STATUS_NOT_FOUND);
    /* Source-rate PCM is expanded by the consumer. A rejected physical sink
     * must restore its source cursor and packet-boundary interpolation state,
     * including when one output block spans more than one source packet. */
    pxa_audio_pcm_info_t info;
    f = (pxa_audio_format_t){11025, 2, 20};
    /* Legacy sinks do not publish OPEN_PCM; configure the shared renderer
     * through its internal opener to exercise the existing rollback path. */
    assert(!audio_open_format(b.context, &f, NULL, &a, false));
    g.gain_db_q8 = -6 * 256;
    assert(!b.commit(b.context, a, &g));
    for (unsigned packet = 0; packet < 4; ++packet) {
        for (unsigned i = 0; i < sizeof(pcm); ++i)
            pcm[i] = (uint8_t)(i * 13753u + packet * 37219u);
        assert(!b.submit(b.context, a, pcm, sizeof(pcm)));
    }
    while (g_audio.voices[0]->count) {
        pxa_audio_mixer_t before = mixer_snapshot(), after = before;
        assert(pxa_audio_mixer_render(&after, expected, PXA_AUDIO_MIXER_FRAME));
        reject = 1;
        for (unsigned retry = 0; retry < 2; ++retry) {
            audio_output_tick(&g_audio);
            assert_mixer_matches(&before);
        }
        reject = 0;
        audio_output_tick(&g_audio);
        assert(!memcmp(expected, rendered, sizeof(expected)));
        assert_mixer_matches(&after);
    }
    b.close(b.context, a);
    pxa_esp_audio_deinitialize();
    assert(!g_audio.initialized && !g_audio.task && !locked);
    assert(pxa_esp_audio_set_pull_device(48000, device_wake, &device_wakes));
    f = (pxa_audio_format_t){22050, 2, 20};
    assert(!b.open_pcm(b.context, &f, &info, &a));
    const unsigned live_packets = PXA_AUDIO_MIXER_PACKETS >= 6 ? 6 : 4;
    assert(info.sink_rate == 48000 && info.sink_channels == 1 &&
           info.queue_frames == live_packets * 441);
    assert(g_audio.initialized && !g_audio.task); /* No extra internal task stack. */
    assert(!pxa_esp_audio_set_pull_device(16000, device_wake, &device_wakes));
    assert(!b.commit(b.context, a, &g));
    assert(!b.submit(b.context, a, pcm, sizeof(pcm)) && device_wakes == 1);
    assert(!b.query(b.context, a, &state) && state.submitted_samples == 160 && !state.flags);
    pxa_esp_audio_set_suspended(true);
    memset(rendered, 1, sizeof(rendered));
    assert(!pxa_esp_audio_render(rendered, 320));
    for (unsigned i = 0; i < 320; ++i) assert(!rendered[i]);
    pxa_esp_audio_set_suspended(false);
    size_t count = 0;
    while ((count += pxa_esp_audio_render(rendered, 320)), g_audio.voices[0]->count) {}
    assert(count == 160u*48000u/22050u);
    assert(!b.query(b.context, a, &state) && state.accepted_samples == 160 && !state.queued_samples);
    b.close(b.context, a);
    /* A burst wakes the pull task once. Full queues must reject writes
     * without counting them, and the next burst after drain must wake it. */
    f = (pxa_audio_format_t){11025, 2, 20};
    assert(!b.open_pcm(b.context, &f, &info, &a));
    assert(info.queue_frames == live_packets * 220);
    assert(!b.commit(b.context, a, &g));
    const unsigned wakes_before = device_wakes;
    uint8_t batch[220 * 4] = {0};
    for (unsigned i = 0; i < live_packets; ++i)
        assert(!b.submit(b.context, a, batch, sizeof(batch)));
    assert(b.submit(b.context, a, batch, sizeof(batch)) == PXA_STATUS_WOULD_BLOCK);
    assert(device_wakes == wakes_before + 1);
    assert(!b.query(b.context, a, &state) && state.queued_samples == info.queue_frames);
    count = 0;
    while (g_audio.voices[0]->count) {
        size_t n = pxa_esp_audio_render(rendered, 320);
        assert(n);
        count += n;
    }
    assert(count == info.queue_frames * 48000u / 11025u);
    assert(!b.submit(b.context, a, batch, sizeof(batch)));
    assert(device_wakes == wakes_before + 2);
    b.close(b.context, a);
    pxa_esp_audio_deinitialize();
    assert(pxa_esp_audio_set_pull_device(16000,device_wake,&device_wakes));
    f=(pxa_audio_format_t){32768,2,20};
    assert(!b.open_pcm(b.context,&f,&info,&a));
    assert(info.sink_rate==16000 && info.sink_channels==1 && info.queue_frames==4u*(32768u/50u));
    pxa_audio_graph_t native_gain={.route=PXA_AUDIO_ROUTE_SPEAKER};
    assert(!b.commit(b.context,a,&native_gain));
    uint8_t native_pcm[548*4];
    for(unsigned i=0;i<548*2;++i){native_pcm[i*2]=0x10;native_pcm[i*2+1]=0x27;}
    assert(!b.submit(b.context,a,native_pcm,sizeof(native_pcm)));
    assert(pxa_esp_audio_render(rendered,320)==267);
    for(unsigned i=0;i<267;++i)assert(rendered[i]==10000);
    for(unsigned i=267;i<320;++i)assert(rendered[i]==0);
    assert(!b.query(b.context,a,&state) && state.submitted_samples==548 &&
        state.accepted_samples==548 && !state.queued_samples);
    b.close(b.context,a);pxa_esp_audio_deinitialize();
    /* Activation teardown must retire queued audio and its allocation while
     * keeping the board pull device usable by a later application. */
    for (unsigned cycle = 0; cycle < 3; ++cycle) {
        uint64_t retired_session;
        assert(!b.open_pcm(b.context, &f, &info, &retired_session));
        assert(!b.commit(b.context, retired_session, &native_gain));
        assert(!b.submit(b.context, retired_session, native_pcm, sizeof(native_pcm)));
        pxa_esp_audio_deinitialize();
        assert(!g_audio.initialized && !g_audio.task && !locked);
        pxa_memory_stats_t retired_stats;
        assert(!pxa_memory_budget_stats(&audio_budget, audio_allocator.owner, &retired_stats));
        assert(!retired_stats.charged[PXA_MEMORY_EXTERNAL]);
        memset(rendered, 1, sizeof(rendered));
        assert(!pxa_esp_audio_render(rendered, PXA_AUDIO_MIXER_FRAME));
        for (unsigned i = 0; i < PXA_AUDIO_MIXER_FRAME; ++i) assert(!rendered[i]);
        assert(b.query(b.context, retired_session, &state) == PXA_STATUS_NOT_FOUND);
        b.close(b.context, retired_session);
        assert(!b.open_pcm(b.context, &f, &info, &a) && a != retired_session);
        assert(!b.commit(b.context, a, &native_gain));
        assert(!b.submit(b.context, a, native_pcm, sizeof(native_pcm)));
        assert(pxa_esp_audio_render(rendered, 320) == 267);
        for (unsigned i = 0; i < 267; ++i) assert(rendered[i] == 10000);
        b.close(b.context, a);
        pxa_esp_audio_deinitialize();
    }
    /* Opt-in speech buffering is independent of the default route. */
    pxa_audio_format_t speech_format={16000,1,20};
    assert(b.open_pcm_buffered);
    if(PXA_AUDIO_MIXER_PACKETS>=24) {
        assert(pxa_esp_audio_set_pull_device(16000,device_wake,&device_wakes));
        assert(!b.open_pcm_buffered(b.context,&speech_format,&info,&a));
        assert(info.queue_frames==7680 && g_audio.voices[0]->buffered);
        assert(!b.commit(b.context,a,&native_gain));
        int16_t sentence[320]; for(unsigned i=0;i<320;++i) sentence[i]=10000;
        const unsigned before_buffered = device_wakes;
        assert(!b.submit(b.context,a,(uint8_t *)sentence,sizeof(sentence)));
        assert(device_wakes == before_buffered + 1);
        assert(!b.submit(b.context,a,(uint8_t *)sentence,sizeof(sentence)));
        for(unsigned tick=0;tick<20;++tick) {
            assert(pxa_esp_audio_render(rendered,320)==320);
            for(unsigned i=0;i<320;++i) assert(!rendered[i]);
        }
        assert(pxa_esp_audio_render(rendered,320)==320);
        for(unsigned i=0;i<320;++i) assert(rendered[i]==10000);
        assert(!b.submit(b.context,a,(uint8_t *)sentence,sizeof(sentence)));
        assert(device_wakes == before_buffered + 1);
        assert(pxa_esp_audio_render(rendered,320)==320);
        assert(pxa_esp_audio_render(rendered,320)==320);
        assert(!pxa_esp_audio_render(rendered,320));
        assert(!b.submit(b.context,a,(uint8_t *)sentence,sizeof(sentence)));
        assert(device_wakes == before_buffered + 2);
        b.close(b.context,a); pxa_esp_audio_deinitialize();
    } else assert(b.open_pcm_buffered(b.context,&speech_format,&info,&a)==PXA_STATUS_UNSUPPORTED);
    pxa_memory_stats_t stats;
    assert(!pxa_memory_budget_stats(&audio_budget, audio_allocator.owner, &stats));
    assert(!stats.charged[PXA_MEMORY_INTERNAL] && !stats.charged[PXA_MEMORY_EXTERNAL]);
    return 0;
}
