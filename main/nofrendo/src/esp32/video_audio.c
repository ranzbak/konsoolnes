// Copyright 2015-2016 Espressif Systems (Shanghai) PTE LTD
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at

//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "bsp/audio.h"
#include "bsp/display.h"
#include "driver/i2s_common.h"
#include "driver/i2s_std.h"
#include "driver/i2s_types.h"
#include "esp_attr.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "hal/lcd_types.h"
#include "mipi_gfx.h"
#include "sdkconfig.h"
#include "soc/timer_group_reg.h"
#include "soc/timer_group_struct.h"
#include <bitmap.h>
#include <event.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <freertos/timers.h>
#include <gui.h>
#include <kbdcontroller.h>
#include <log.h>
#include <math.h>
#include <nes/nes.h>
#include <nes/nes_pal.h>
#include <nes/nesinput.h>
#include <nofconfig.h>
#include <noftypes.h>
#include <osd.h>
#include <pretty_effect.h>
#include <sndhrdw/nes_apu.h>
#include <stdint.h>
#include <string.h>

#define AUDIO_SAMPLERATE    22050
#define AUDIO_BUFFER_LENGTH 64
#define AUDIO_GAIN          2
#define BITS_PER_SAMPLE     16
// Always bits_per_sample / 8
#define BYTES_PER_SAMPLE    2
#define I2S_DEVICE_ID       0

#define DEFAULT_WIDTH  320 // 256
#define DEFAULT_HEIGHT 240 // NES_VISIBLE_HEIGHT

static const char* TAG = "video_audio";

static int xWidth;
static int yHight;

static esp_timer_handle_t timer;
static void (*timer_func)(void);

static void timer_callback(void* arg) {
    timer_func();
}

void osd_settimerfreq(int frequency) {
    if (timer != NULL) {
        esp_timer_restart(timer, 1000000 / frequency);
    }
}

i2s_chan_handle_t i2s_handle;

// Seemingly, this will be called only once. Should call func with a freq of frequency,
int osd_installtimer(int frequency, void* func, int funcsize, void* counter, int countersize) {
    ESP_LOGI(TAG, "Timer install, freq=%d\n", frequency);
    // An esp_timer, not a FreeRTOS timer: at a 100 Hz tick rate a FreeRTOS
    // timer can only run at 100, 50, 33... Hz, not at the NES's 60 Hz.
    timer_func                       = (void (*)(void))func;
    const esp_timer_create_args_t args = {
        .callback = timer_callback,
        .name     = "nes",
    };
    esp_err_t res = esp_timer_create(&args, &timer);
    if (res == ESP_OK) {
        res = esp_timer_start_periodic(timer, 1000000 / frequency);
    }
    if (res != ESP_OK) {
        ESP_LOGE(TAG, "Starting the frame timer failed: %s", esp_err_to_name(res));
        return -1;
    }
    return 0;
}

/*
** Audio
*/
static void (*audio_callback)(void* buffer, int length) = NULL;
#if CONFIG_SOUND_ENABLED
QueueHandle_t queue;
static void*  audio_buffer;
#endif

// Union for left and right audio channel to uint32_t
union MonoToStereo {
    uint32_t val;
    struct
    {
        int16_t l;
        int16_t r;
    };
};

static void do_audio_frame() {

#if CONFIG_SOUND_ENABLED
    if (!audio_callback || getVolume() <= 0) {
        // i2s_zero_dma_buffer(I2S_DEVICE_ID);
        return;
    }
    int16_t*                  bufS             = (int16_t*)audio_buffer;
    static int                sampleRemainder  = 0;
    static uint32_t           stereo_sample;
    static uint8_t            i2s_stereo_out[AUDIO_BUFFER_LENGTH * 2 * 2]; // 16-bit stereo data
    static size_t             written = -1;
    static union MonoToStereo stereo;

    // AUDIO_SAMPLERATE is not a multiple of the frame rate (22050 / 60 = 367.5):
    // carry the remainder, so that each second has exactly AUDIO_SAMPLERATE samples.
    sampleRemainder      += AUDIO_SAMPLERATE;
    int samplesRemaining  = sampleRemainder / NES_REFRESH_RATE;
    sampleRemainder      -= samplesRemaining * NES_REFRESH_RATE;

    while (samplesRemaining) {
        int size = AUDIO_BUFFER_LENGTH > samplesRemaining ? samplesRemaining : AUDIO_BUFFER_LENGTH;
        // int size = AUDIO_BUFFER_LENGTH;
        apu_process(audio_buffer, size);
        // audio_callback(audio_buffer, n);  Why does this crash??
        // for (int i = 0; i < n; i++)
        // {
        //     int16_t  sample         = bufS[i];
        //     uint16_t unsignedSample = sample ^ 0x8000;
        //     bufU[i]                 = unsignedSample;
        // }
        for (size_t i = 0; i < size; i++) {
            // The APU gives signed 16-bit samples, as I2S wants them, but
            // its mix stays far below full scale: amplify and clip
            int32_t sample = bufS[i] * AUDIO_GAIN;
            if (sample > INT16_MAX) {
                sample = INT16_MAX;
            } else if (sample < INT16_MIN) {
                sample = INT16_MIN;
            }
            stereo.l      = (int16_t)sample;
            stereo.r      = (int16_t)sample;
            stereo_sample = stereo.val;

            ((uint32_t*)(i2s_stereo_out))[i] = stereo_sample;
        }

        i2s_channel_write(i2s_handle, i2s_stereo_out, BYTES_PER_SAMPLE * 2 * size, &written, 12);
        samplesRemaining -= size;
    }
#endif
}

void osd_setsound(void (*playfunc)(void* buffer, int length)) {
    // Indicates we should call playfunc() to get more data.
    audio_callback = playfunc;
}

static void osd_stopsound(void) {
    audio_callback = NULL;
    printf("Sound stopped.\n");
    // i2s_stop(I2S_DEVICE_ID);
    // free(audio_buffer);
}

static int osd_init_sound(void) {
#if CONFIG_SOUND_ENABLED
    // bsp_device_initialize() sets up the codec and the I2S channel:
    // use that channel at the emulator's sample rate.
    ESP_LOGI(TAG, "Initializing BSP audio interface");
    bsp_audio_set_volume(0);
    esp_err_t res = bsp_audio_get_i2s_handle(&i2s_handle);
    if (res != ESP_OK || i2s_handle == NULL) {
        ESP_LOGE(TAG, "Getting the I2S channel failed");
        return res != ESP_OK ? res : ESP_FAIL;
    }

    i2s_channel_disable(i2s_handle);
    res = bsp_audio_set_rate(AUDIO_SAMPLERATE);
    if (res != ESP_OK) {
        ESP_LOGE(TAG, "Setting the audio sample rate failed");
        return res;
    }
    res = i2s_channel_enable(i2s_handle);
    if (res != ESP_OK) {
        ESP_LOGE(TAG, "Enabling I2S channel failed");
        return res;
    }

    ESP_LOGI(TAG, "Enable amplifier for audio output");
    bsp_audio_set_volume(getVolume());
    bsp_audio_set_amplifier(true);

    audio_buffer       = malloc(BYTES_PER_SAMPLE * 2 * AUDIO_BUFFER_LENGTH);
    printf("Finished initializing sound\n");

#endif

    audio_callback = NULL;

    return 0;
}

void osd_getsoundinfo(sndinfo_t* info) {
    info->sample_rate = AUDIO_SAMPLERATE;
    info->bps         = BITS_PER_SAMPLE; // Internal DAC is only 8-bit anyway
}

/*
** Video
*/

static int       init(int width, int height);
static void      shutdown(void);
static int       set_mode(int width, int height);
static void      set_palette(rgb_t* pal);
static void      clear(uint8_t color);
static bitmap_t* lock_write(void);
static void      free_write(int num_dirties, rect_t* dirty_rects);
static void      custom_blit(bitmap_t* bmp, int num_dirties, rect_t* dirty_rects);
static char      fb[1]; // dummy

// Used to synchronize the PPA blit with the main loop
QueueHandle_t vidQueue;

viddriver_t ppaDriver = {
    "ESP32 P4 PPA driver", /* name */
    init,                  /* init */
    shutdown,              /* shutdown */
    set_mode,              /* set_mode */
    set_palette,           /* set_palette */
    clear,                 /* clear */
    lock_write,            /* lock_write */
    free_write,            /* free_write */
    custom_blit,           /* custom_blit */
    false                  /* invalidate flag */
};

bitmap_t* myBitmap;

void osd_getvideoinfo(vidinfo_t* info) {
    esp_err_t res = bsp_display_get_parameters(&info->default_width, &info->default_height, NULL, NULL);
    if (res != ESP_OK) {
        printf("Failed to get display parameters: %d\n", res);
        exit(1);
    }
    info->default_width  = DEFAULT_WIDTH;
    info->default_height = DEFAULT_HEIGHT;
    info->driver         = &ppaDriver;
}

/* flip between full screen and windowed */
void osd_togglefullscreen(int code) {
    // We don't do Windowed
}

/* initialise video */
static int init(int width, int height) {
    return 0;
}

static void shutdown(void) {
}

/* set a video mode */
static int set_mode(int width, int height) {
    return 0;
}

uint16_t DRAM_ATTR myPalette[256];

/* copy nes palette over to hardware */
static void set_palette(rgb_t* pal) {
    uint16_t c;

    int i;

    for (i = 0; i < 256; i++) {
        c            = (pal[i].b >> 3) + ((pal[i].g >> 2) << 5) + ((pal[i].r >> 3) << 11);
        myPalette[i] = c;
    }
}

/* clear all frames to a particular color */
static void clear(uint8_t color) {
    //   SDL_FillRect(mySurface, 0, color);
}

/* acquire the directbuffer for writing */
static bitmap_t* lock_write(void) {
    //   SDL_LockSurface(mySurface);
    myBitmap = bmp_createhw((uint8_t*)fb, xWidth, yHight, xWidth * 2); // DEFAULT_WIDTH, DEFAULT_HEIGHT,
                                                                       // DEFAULT_WIDTH*2);
    return myBitmap;
}

/* release the resource */
static void free_write(int num_dirties, rect_t* dirty_rects) {
    bmp_destroy(&myBitmap);
}

static void custom_blit(bitmap_t* bmp, int num_dirties, rect_t* dirty_rects) {
    xQueueSend(vidQueue, &bmp, 0);
    do_audio_frame();
}

// This runs on core 1.
static void videoTask(void* arg) {
    static const int x = 0, y = 0;
    static bitmap_t* bmp = NULL;

    xWidth = DEFAULT_WIDTH;
    yHight = DEFAULT_HEIGHT;
    // x      = (DEFAULT_WIDTH - xWidth) / 2;
    // y      = ((DEFAULT_HEIGHT - yHight) / 2);
    while (1) {
        xQueueReceive(vidQueue, &bmp, portMAX_DELAY);
        mipi_write_frame(x, y, xWidth, yHight, (const uint8_t*)bmp->data, getXStretch(), getYStretch());
        // Reset watchdog timer
        // TODO: Watchdog reset needed?
        // TIMERG0.wdt_wprotect = TIMG_WDT_WKEY_VALUE;
        // TIMERG0.wdt_feed     = 1;
        // TIMERG0.wdt_wprotect = 0;
    }
}

/*
** Input
*/

static void osd_initinput() {
    kbdControllerInit();
}

void osd_getinput(void) {
    // Note: These are in the order of PSX controller bitmasks (see psxcontroller.c)
    const int  ev[16] = {event_joypad1_select,
                         0,
                         0,
                         event_joypad1_start,
                         event_joypad1_up,
                         event_joypad1_right,
                         event_joypad1_down,
                         event_joypad1_left,
                         0,
                         event_hard_reset,
                         0,
                         event_soft_reset,
                         0,
                         event_joypad1_a,
                         event_joypad1_b,
                         0};
    static int oldb   = 0xffff;
    int        b      = kbdReadInput();
    int        chg    = b ^ oldb;
    int        x;
    oldb = b;
    event_t evh;
    //	printf("Input: %x\n", b);
    for (x = 0; x < 16; x++) {
        if (chg & 1) {
            evh = event_get(ev[x]);
            if (evh) {
                evh((b & 1) ? INP_STATE_BREAK : INP_STATE_MAKE);
            }
        }
        chg >>= 1;
        b   >>= 1;
    }
}

static void osd_freeinput(void) {
}

void osd_getmouse(int* x, int* y, int* button) {
}

/*
** Shutdown
*/

/* this is at the bottom, to eliminate warnings */
void osd_shutdown() {
    osd_stopsound();
    osd_freeinput();
}

static int logprint(const char* string) {
    return printf("%s", string);
}

/*
** Startup
*/

int osd_init() {
    log_chain_logfunc(logprint);

    if (osd_init_sound())
        return -1;
    printf("free heap after sound init: %d\n", xPortGetFreeHeapSize());
    mipi_init();
    mipi_write_frame(0, 0, DEFAULT_WIDTH, DEFAULT_HEIGHT, NULL, false, false);
    vidQueue = xQueueCreate(1, sizeof(bitmap_t*));
    xTaskCreatePinnedToCore(&videoTask, "videoTask", 2048, NULL, 5, NULL, 1);
    osd_initinput();
    printf("free heap after input init: %d\n", xPortGetFreeHeapSize());
    return 0;
}
