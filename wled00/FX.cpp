/*
  WS2812FX.cpp contains all effect methods
  Harm Aldick - 2016
  www.aldick.org

  Copyright (c) 2016  Harm Aldick
  Licensed under the EUPL v. 1.2 or later
  Adapted from code originally licensed under the MIT license

  Modified heavily for WLED
*/

#include "wled.h"
#include "FX.h"
#include "fontmanager.h"
#include "fcn_declare.h"
#include "colors.h"
#include "prng.h"

#define FX_FALLBACK_STATIC { mode_static(); return; }

#if !(defined(WLED_DISABLE_PARTICLESYSTEM2D) && defined(WLED_DISABLE_PARTICLESYSTEM1D))
  #include "FXparticleSystem.h" // include particle system code only if at least one system is enabled
  #ifdef WLED_DISABLE_PARTICLESYSTEM2D
    #define WLED_PS_DONT_REPLACE_2D_FX
  #endif
  #ifdef WLED_DISABLE_PARTICLESYSTEM1D
    #define WLED_PS_DONT_REPLACE_1D_FX
  #endif
  #ifdef ESP8266
    #if !defined(WLED_DISABLE_PARTICLESYSTEM2D) && !defined(WLED_DISABLE_PARTICLESYSTEM1D)
      #error ESP8266 does not support 1D and 2D particle systems simultaneously. Please disable one of them.
    #endif
  #endif
#else
  #define WLED_PS_DONT_REPLACE_1D_FX
  #define WLED_PS_DONT_REPLACE_2D_FX
#endif
#ifdef WLED_PS_DONT_REPLACE_FX
  #define WLED_PS_DONT_REPLACE_1D_FX
  #define WLED_PS_DONT_REPLACE_2D_FX
#endif

 //////////////
 // DEV INFO //
 //////////////
/*
  information for FX metadata strings: https://kno.wled.ge/interfaces/json-api/#effect-metadata

  Audio Reactive: use the following code to pass usermod variables to effect

  uint8_t  *binNum = (uint8_t*)&SEGENV.aux1, *maxVol = (uint8_t*)(&SEGENV.aux1+1); // just in case assignment
  bool      samplePeak = false;
  float     FFT_MajorPeak = 1.0;
  uint8_t  *fftResult = nullptr;
  float    *fftBin = nullptr;
  um_data_t *um_data = getAudioData();
  volumeSmth    = *(float*)   um_data->u_data[0];
  volumeRaw     = *(float*)   um_data->u_data[1];
  fftResult     =  (uint8_t*) um_data->u_data[2];
  samplePeak    = *(uint8_t*) um_data->u_data[3];
  FFT_MajorPeak = *(float*)   um_data->u_data[4];
  my_magnitude  = *(float*)   um_data->u_data[5];
  maxVol        =  (uint8_t*) um_data->u_data[6];  // requires UI element (SEGMENT.customX?), changes source element
  binNum        =  (uint8_t*) um_data->u_data[7];  // requires UI element (SEGMENT.customX?), changes source element
  fftBin        =  (float*)   um_data->u_data[8];
*/

#define IBN 5100
// paletteBlend: 0 - wrap when moving, 1 - always wrap, 2 - never wrap, 3 - none (undefined)
#define PALETTE_SOLID_WRAP   (paletteBlend == 1 || paletteBlend == 3)
#define PALETTE_MOVING_WRAP !(paletteBlend == 2 || (paletteBlend == 0 && SEGMENT.speed == 0))

#define indexToVStrip(index, stripNr) ((index) | (int((stripNr)+1)<<16))

// a few constants needed for AudioReactive effects
// for 22Khz sampling
#define MAX_FREQUENCY   11025    // sample frequency / 2 (as per Nyquist criterion)
#define MAX_FREQ_LOG10  4.04238f // log10(MAX_FREQUENCY)
// for 20Khz sampling
//#define MAX_FREQUENCY   10240
//#define MAX_FREQ_LOG10  4.0103f
// for 10Khz sampling
//#define MAX_FREQUENCY   5120
//#define MAX_FREQ_LOG10  3.71f

static PRNG prng(hw_random()); // pseudo-random number generator class, seed = hardware random number

// effect utility functions
static uint8_t sin_gap(uint16_t in) {
  if (in & 0x100) return 0;
  return sin8_t(in + 192); // correct phase shift of sine so that it starts and stops at 0
}

/*
 * Generates a tristate square wave w/ attac & decay
 * @param x input value 0-255
 * @param pulsewidth 0-127
 * @param attdec attack & decay, max. pulsewidth / 2
 * @returns signed waveform value
 */
static int8_t tristate_square8(uint8_t x, uint8_t pulsewidth, uint8_t attdec) {
  int8_t a = 127;
  if (x > 127) {
    a = -127;
    x -= 127;
  }

  if (x < attdec) { //inc to max
    return (int16_t) x * a / attdec;
  }
  else if (x < pulsewidth - attdec) { //max
    return a;
  }
  else if (x < pulsewidth) { //dec to 0
    return (int16_t) (pulsewidth - x) * a / attdec;
  }
  return 0;
}

static um_data_t* getAudioData() {
  um_data_t *um_data;
  if (!UsermodManager::getUMData(&um_data, USERMOD_ID_AUDIOREACTIVE)) {
    // add support for no audio
    um_data = simulateSound(SEGMENT.soundSim);
  }
  return um_data;
}


// effect functions

/*
 * No blinking. Just plain old static light.
 */
void mode_static(void) {
  SEGMENT.fill(SEGCOLOR(0));
}
static const char _data_FX_MODE_STATIC[] PROGMEM = "Solid";

/*
 * Copy a segment and perform (optional) color adjustments
 */
void mode_copy_segment(void) {
  uint32_t sourceid = SEGMENT.custom3;
  if (sourceid >= strip.getSegmentsNum() || sourceid == strip.getCurrSegmentId()) { // invalid source
    SEGMENT.fadeToBlackBy(5); // fade out
  }
  Segment& sourcesegment = strip.getSegment(sourceid);

  if (sourcesegment.isActive()) {
    CRGBW color;
    if(sourcesegment.is2D()) { // 2D source, note: 2D to 1D just copies the first row (or first column if 'Switch axis' is checked in FX)
      for (unsigned y = 0; y < SEGMENT.vHeight(); y++) {
        for (unsigned x = 0; x < SEGMENT.vWidth(); x++) {
          unsigned sx = x; // source coordinates
          unsigned sy = y;
          if(SEGMENT.check1) std::swap(sx, sy); // flip axis
          if(SEGMENT.check2) {
            color = strip.getPixelColorXY(sx + sourcesegment.start, sy + sourcesegment.startY); // read from global buffer (reads the last rendered frame)
          }
          else {
            sourcesegment.setDrawDimensions(); // set to source segment dimensions
            color = sourcesegment.getPixelColorXY(sx, sy); // read from segment buffer
          }
          adjust_color(color, SEGMENT.intensity, SEGMENT.custom1, SEGMENT.custom2); // hue shif, sat change, value change
          SEGMENT.setDrawDimensions(); // reset to current segment dimensions
          SEGMENT.setPixelColorXY(x, y, color);
        }
      }
    } else { // 1D source, source can be expanded into 2D
      for (unsigned i = 0; i < SEGMENT.vLength(); i++) {
        if(SEGMENT.check2) {
          color = strip.getPixelColorNoMap(i + sourcesegment.start); // read from global buffer (reads the last rendered frame)
        }
        else {
          sourcesegment.setDrawDimensions(); // set to source segment dimensions
          color = sourcesegment.getPixelColor(i);
        }
        adjust_color(color, SEGMENT.intensity, SEGMENT.custom1, SEGMENT.custom2); // hue shif, sat change, value change
        SEGMENT.setDrawDimensions(); // reset to current segment dimensions
        SEGMENT.setPixelColor(i, color);
      }
    }
  }
}
static const char _data_FX_MODE_COPY[] PROGMEM = "Copy Segment@,Color shift,Lighten,Brighten,ID,Axis(2D),FullStack(last frame);;;12;ix=0,c1=0,c2=0,c3=0";


/*
 * Blink/strobe function
 * Alternate between color1 and color2
 * if(strobe == true) then create a strobe effect
 */
void blink(uint32_t color1, uint32_t color2, bool strobe, bool do_palette) {
  uint32_t cycleTime = (255 - SEGMENT.speed)*20;
  uint32_t onTime = FRAMETIME;
  if (!strobe) onTime += ((cycleTime * SEGMENT.intensity) >> 8);
  cycleTime += FRAMETIME*2;
  uint32_t it = strip.now / cycleTime;
  uint32_t rem = strip.now % cycleTime;

  bool on = false;
  if (it != SEGENV.step //new iteration, force on state for one frame, even if set time is too brief
      || rem <= onTime) {
    on = true;
  }

  SEGENV.step = it; //save previous iteration

  uint32_t color = on ? color1 : color2;
  if (color == color1 && do_palette)
  {
    for (unsigned i = 0; i < SEGLEN; i++) {
      SEGMENT.setPixelColor(i, SEGMENT.color_from_palette(i, true, PALETTE_SOLID_WRAP, 0));
    }
  } else SEGMENT.fill(color);
}


/*
 * Normal blinking. Intensity sets duty cycle.
 */
void mode_blink(void) {
  blink(SEGCOLOR(0), SEGCOLOR(1), false, true);
}
static const char _data_FX_MODE_BLINK[] PROGMEM = "Blink@!,Duty cycle;!,!;!;01";


/*
 * Classic Blink effect. Cycling through the rainbow.
 */
void mode_blink_rainbow(void) {
  blink(SEGMENT.color_wheel(SEGENV.call & 0xFF), SEGCOLOR(1), false, false);
}
static const char _data_FX_MODE_BLINK_RAINBOW[] PROGMEM = "Blink Rainbow@Frequency,Blink duration;!,!;!;01";


/*
 * Classic Strobe effect.
 */
void mode_strobe(void) {
  return blink(SEGCOLOR(0), SEGCOLOR(1), true, true);
}
static const char _data_FX_MODE_STROBE[] PROGMEM = "Strobe@!;!,!;!;01";


/*
 * Classic Strobe effect. Cycling through the rainbow.
 */
void mode_strobe_rainbow(void) {
  return blink(SEGMENT.color_wheel(SEGENV.call & 0xFF), SEGCOLOR(1), true, false);
}
static const char _data_FX_MODE_STROBE_RAINBOW[] PROGMEM = "Strobe Rainbow@!;,!;!;01";


/*
 * Color wipe function
 * LEDs are turned on (color1) in sequence, then turned off (color2) in sequence.
 * if (bool rev == true) then LEDs are turned off in reverse order
 */
void color_wipe(bool rev, bool useRandomColors) {
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;
  uint32_t cycleTime = 750 + (255 - SEGMENT.speed)*150;
  uint32_t perc = strip.now % cycleTime;
  unsigned prog = (perc * 65535) / cycleTime;
  bool back = (prog > 32767);
  if (back) {
    prog -= 32767;
    if (SEGENV.step == 0) SEGENV.step = 1;
  } else {
    if (SEGENV.step == 2) SEGENV.step = 3; //trigger color change
  }

  if (useRandomColors) {
    if (SEGENV.call == 0) {
      SEGENV.aux0 = hw_random8();
      SEGENV.step = 3;
    }
    if (SEGENV.step == 1) { //if flag set, change to new random color
      SEGENV.aux1 = get_random_wheel_index(SEGENV.aux0);
      SEGENV.step = 2;
    }
    if (SEGENV.step == 3) {
      SEGENV.aux0 = get_random_wheel_index(SEGENV.aux1);
      SEGENV.step = 0;
    }
  }

  unsigned ledIndex = (prog * SEGLEN) >> 15;
  uint16_t rem = (prog * SEGLEN) * 2; //mod 0xFFFF by truncating
  rem /= (SEGMENT.intensity +1);
  if (rem > 255) rem = 255;

  uint32_t col1 = useRandomColors? SEGMENT.color_wheel(SEGENV.aux1) : SEGCOLOR(1);
  for (unsigned i = 0; i < SEGLEN; i++)
  {
    unsigned index = (rev && back)? SEGLEN -1 -i : i;
    uint32_t col0 = useRandomColors? SEGMENT.color_wheel(SEGENV.aux0) : SEGMENT.color_from_palette(index, true, PALETTE_SOLID_WRAP, 0);

    if (i < ledIndex)
    {
      SEGMENT.setPixelColor(index, back? col1 : col0);
    } else
    {
      SEGMENT.setPixelColor(index, back? col0 : col1);
      if (i == ledIndex) SEGMENT.setPixelColor(index, color_blend(back? col0 : col1, back? col1 : col0, uint8_t(rem)));
    }
  }
}


/*
 * Lights all LEDs one after another.
 */
void mode_color_wipe(void) {
  color_wipe(false, false);
}
static const char _data_FX_MODE_COLOR_WIPE[] PROGMEM = "Wipe@!,!;!,!;!";


/*
 * Lights all LEDs one after another. Turns off opposite
 */
void mode_color_sweep(void) {
  color_wipe(true, false);
}
static const char _data_FX_MODE_COLOR_SWEEP[] PROGMEM = "Sweep@!,!;!,!;!";


/*
 * Turns all LEDs after each other to a random color.
 * Then starts over with another color.
 */
void mode_color_wipe_random(void) {
  color_wipe(false, true);
}
static const char _data_FX_MODE_COLOR_WIPE_RANDOM[] PROGMEM = "Wipe Random@!;;!";


/*
 * Random color introduced alternating from start and end of strip.
 */
void mode_color_sweep_random(void) {
  color_wipe(true, true);
}
static const char _data_FX_MODE_COLOR_SWEEP_RANDOM[] PROGMEM = "Sweep Random@!;;!";


/*
 * Lights all LEDs up in one random color. Then switches them
 * to the next random color.
 */
void mode_random_color(void) {
  uint32_t cycleTime = 200 + (255 - SEGMENT.speed)*50;
  uint32_t it = strip.now / cycleTime;
  uint32_t rem = strip.now % cycleTime;
  unsigned fadedur = (cycleTime * SEGMENT.intensity) >> 8;

  uint32_t fade = 255;
  if (fadedur) {
    fade = (rem * 255) / fadedur;
    if (fade > 255) fade = 255;
  }

  if (SEGENV.call == 0) {
    SEGENV.aux0 = hw_random8();
    SEGENV.step = 2;
  }
  if (it != SEGENV.step) //new color
  {
    SEGENV.aux1 = SEGENV.aux0;
    SEGENV.aux0 = get_random_wheel_index(SEGENV.aux0); //aux0 will store our random color wheel index
    SEGENV.step = it;
  }

  SEGMENT.fill(color_blend(SEGMENT.color_wheel(SEGENV.aux1), SEGMENT.color_wheel(SEGENV.aux0), uint8_t(fade)));
}
static const char _data_FX_MODE_RANDOM_COLOR[] PROGMEM = "Random Colors@!,Fade time;;!;01";


/*
 * Lights every LED in a random color. Changes all LED at the same time
 * to new random colors.
 */
void mode_dynamic(void) {
  if (!SEGENV.allocateData(SEGLEN)) FX_FALLBACK_STATIC; //allocation failed

  if(SEGENV.call == 0) {
    //SEGMENT.fill(BLACK);
    for (unsigned i = 0; i < SEGLEN; i++) SEGENV.data[i] = hw_random8();
  }

  uint32_t cycleTime = 50 + (255 - SEGMENT.speed)*15;
  uint32_t it = strip.now / cycleTime;
  if (it != SEGENV.step && SEGMENT.speed != 0) //new color
  {
    for (unsigned i = 0; i < SEGLEN; i++) {
      if (hw_random8() <= SEGMENT.intensity) SEGENV.data[i] = hw_random8(); // random color index
    }
    SEGENV.step = it;
  }

  if (SEGMENT.check1) {
    for (unsigned i = 0; i < SEGLEN; i++) {
      SEGMENT.blendPixelColor(i, SEGMENT.color_wheel(SEGENV.data[i]), 16);
    }
  } else {
    for (unsigned i = 0; i < SEGLEN; i++) {
      SEGMENT.setPixelColor(i, SEGMENT.color_wheel(SEGENV.data[i]));
    }
  }
}
static const char _data_FX_MODE_DYNAMIC[] PROGMEM = "Dynamic@!,!,,,,Smooth;;!";


/*
 * effect "Dynamic" with smooth color-fading
 */
void mode_dynamic_smooth(void) {
  bool old = SEGMENT.check1;
  SEGMENT.check1 = true;
  mode_dynamic();
  SEGMENT.check1 = old;
 }
static const char _data_FX_MODE_DYNAMIC_SMOOTH[] PROGMEM = "Dynamic Smooth@!,!;;!";


/*
 * Does the "standby-breathing" of well known i-Devices.
 */
void mode_breath(void) {
  unsigned var = 0;
  unsigned counter = (strip.now * ((SEGMENT.speed >> 3) +10)) & 0xFFFFU;
  counter = (counter >> 2) + (counter >> 4); //0-16384 + 0-2048
  if (counter < 16384) {
    if (counter > 8192) counter = 8192 - (counter - 8192);
    var = sin16_t(counter) / 103; //close to parabolic in range 0-8192, max val. 23170
  }

  uint8_t lum = 30 + var;
  for (unsigned i = 0; i < SEGLEN; i++) {
    SEGMENT.setPixelColor(i, color_blend(SEGCOLOR(1), SEGMENT.color_from_palette(i, true, PALETTE_SOLID_WRAP, 0), lum));
  }

}
static const char _data_FX_MODE_BREATH[] PROGMEM = "Breathe@!;!,!;!;01";


/*
 * Fades the LEDs between two colors
 */
void mode_fade(void) {
  unsigned counter = (strip.now * ((SEGMENT.speed >> 3) +10));
  uint8_t lum = triwave16(counter) >> 8;

  for (unsigned i = 0; i < SEGLEN; i++) {
    SEGMENT.setPixelColor(i, color_blend(SEGCOLOR(1), SEGMENT.color_from_palette(i, true, PALETTE_SOLID_WRAP, 0), lum));
  }
}
static const char _data_FX_MODE_FADE[] PROGMEM = "Fade@!;!,!;!;01";


/*
 * Scan mode parent function
 */
void scan(bool dual) {
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;
  uint32_t cycleTime = 750 + (255 - SEGMENT.speed)*150;
  uint32_t perc = strip.now % cycleTime;
  int prog = (perc * 65535) / cycleTime;
  int size = 1 + ((SEGMENT.intensity * SEGLEN) >> 9);
  int ledIndex = (prog * ((SEGLEN *2) - size *2)) >> 16;

  if (!SEGMENT.check2) SEGMENT.fill(SEGCOLOR(1));

  int led_offset = ledIndex - (SEGLEN - size);
  led_offset = abs(led_offset);

  if (dual) {
    for (int j = led_offset; j < led_offset + size; j++) {
      unsigned i2 = SEGLEN -1 -j;
      SEGMENT.setPixelColor(i2, SEGMENT.color_from_palette(i2, true, PALETTE_SOLID_WRAP, (SEGCOLOR(2))? 2:0));
    }
  }

  for (int j = led_offset; j < led_offset + size; j++) {
    SEGMENT.setPixelColor(j, SEGMENT.color_from_palette(j, true, PALETTE_SOLID_WRAP, 0));
  }
}


/*
 * Runs a single pixel back and forth.
 */
void mode_scan(void) {
  scan(false);
}
static const char _data_FX_MODE_SCAN[] PROGMEM = "Scan@!,# of dots,,,,,Overlay;!,!,!;!";


/*
 * Runs two pixel back and forth in opposite directions.
 */
void mode_dual_scan(void) {
  scan(true);
}
static const char _data_FX_MODE_DUAL_SCAN[] PROGMEM = "Scan Dual@!,# of dots,,,,,Overlay;!,!,!;!";


/*
 * Cycles all LEDs at once through a rainbow.
 */
void mode_rainbow(void) {
  unsigned counter = (strip.now * ((SEGMENT.speed >> 2) +2)) & 0xFFFF;
  counter = counter >> 8;

  if (SEGMENT.intensity < 128){
    SEGMENT.fill(color_blend(SEGMENT.color_wheel(counter),WHITE,uint8_t(128-SEGMENT.intensity)));
  } else {
    SEGMENT.fill(SEGMENT.color_wheel(counter));
  }
}
static const char _data_FX_MODE_RAINBOW[] PROGMEM = "Colorloop@!,Saturation;;!;01";


/*
 * Cycles a rainbow over the entire string of LEDs.
 */
void mode_rainbow_cycle(void) {
  unsigned counter = (strip.now * ((SEGMENT.speed >> 2) +2)) & 0xFFFF;
  counter = counter >> 8;

  for (unsigned i = 0; i < SEGLEN; i++) {
    //intensity/29 = 0 (1/16) 1 (1/8) 2 (1/4) 3 (1/2) 4 (1) 5 (2) 6 (4) 7 (8) 8 (16)
    uint8_t index = (i * (16 << (SEGMENT.intensity /29)) / SEGLEN) + counter;
    SEGMENT.setPixelColor(i, SEGMENT.color_wheel(index));
  }
}
static const char _data_FX_MODE_RAINBOW_CYCLE[] PROGMEM = "Rainbow@!,Size;;!";


/*
 * Alternating pixels running function.
 */
static void running(uint32_t color1, uint32_t color2, bool theatre = false) {
  int width = (theatre ? 3 : 1) + (SEGMENT.intensity >> 4);  // window
  uint32_t cycleTime = 50 + (255 - SEGMENT.speed);
  uint32_t it = strip.now / cycleTime;
  bool usePalette = color1 == SEGCOLOR(0);

  for (unsigned i = 0; i < SEGLEN; i++) {
    uint32_t col = color2;
    if (usePalette) color1 = SEGMENT.color_from_palette(i, true, PALETTE_SOLID_WRAP, 0);
    if (theatre) {
      if ((i % width) == SEGENV.aux0) col = color1;
    } else {
      int pos = (i % (width<<1));
      if ((pos < SEGENV.aux0-width) || ((pos >= SEGENV.aux0) && (pos < SEGENV.aux0+width))) col = color1;
    }
    SEGMENT.setPixelColor(i,col);
  }

  if (it != SEGENV.step) {
    SEGENV.aux0 = (SEGENV.aux0 +1) % (theatre ? width : (width<<1));
    SEGENV.step = it;
  }
}


/*
 * Theatre-style crawling lights.
 * Inspired by the Adafruit examples.
 */
void mode_theater_chase(void) {
  running(SEGCOLOR(0), SEGCOLOR(1), true);
}
static const char _data_FX_MODE_THEATER_CHASE[] PROGMEM = "Theater@!,Gap size;!,!;!";


/*
 * Theatre-style crawling lights with rainbow effect.
 * Inspired by the Adafruit examples.
 */
void mode_theater_chase_rainbow(void) {
  running(SEGMENT.color_wheel(SEGENV.step), SEGCOLOR(1), true);
}
static const char _data_FX_MODE_THEATER_CHASE_RAINBOW[] PROGMEM = "Theater Rainbow@!,Gap size;,!;!";


/*
 * Running lights effect with smooth sine transition base.
 */
static void running_base(bool saw, bool dual=false) {
  unsigned x_scale = SEGMENT.intensity >> 2;
  uint32_t counter = (strip.now * SEGMENT.speed) >> 9;

  for (unsigned i = 0; i < SEGLEN; i++) {
    unsigned a = i*x_scale - counter;
    if (saw) {
      a &= 0xFF;
      if (a < 16)
      {
        a = 192 + a*8;
      } else {
        a = map(a,16,255,64,192);
      }
      a = 255 - a;
    }
    uint8_t s = dual ? sin_gap(a) : sin8_t(a);
    uint32_t ca = color_blend(SEGCOLOR(1), SEGMENT.color_from_palette(i, true, PALETTE_SOLID_WRAP, 0), s);
    if (dual) {
      unsigned b = (SEGLEN-1-i)*x_scale - counter;
      uint8_t t = sin_gap(b);
      uint32_t cb = color_blend(SEGCOLOR(1), SEGMENT.color_from_palette(i, true, PALETTE_SOLID_WRAP, 2), t);
      ca = color_blend(ca, cb, uint8_t(127));
    }
    SEGMENT.setPixelColor(i, ca);
  }
}


/*
 * Running lights in opposite directions.
 * Idea: Make the gap width controllable with a third slider in the future
 */
void mode_running_dual(void) {
  running_base(false, true);
}
static const char _data_FX_MODE_RUNNING_DUAL[] PROGMEM = "Running Dual@!,Wave width;L,!,R;!";


/*
 * Running lights effect with smooth sine transition.
 */
void mode_running_lights(void) {
  running_base(false);
}
static const char _data_FX_MODE_RUNNING_LIGHTS[] PROGMEM = "Running@!,Wave width;!,!;!";


/*
 * Running lights effect with sawtooth transition.
 */
void mode_saw(void) {
  running_base(true);
}
static const char _data_FX_MODE_SAW[] PROGMEM = "Saw@!,Width;!,!;!";


/*
 * Blink several LEDs in random colors on, reset, repeat.
 * Inspired by www.tweaking4all.com/hardware/arduino/adruino-led-strip-effects/
 */
void mode_twinkle(void) {
  SEGMENT.fade_out(224);

  uint32_t cycleTime = 20 + (255 - SEGMENT.speed)*5;
  uint32_t it = strip.now / cycleTime;
  if (it != SEGENV.step)
  {
    unsigned maxOn = map(SEGMENT.intensity, 0, 255, 1, SEGLEN); // make sure at least one LED is on
    if (SEGENV.aux0 >= maxOn)
    {
      SEGENV.aux0 = 0;
      SEGENV.aux1 = hw_random(); //new seed for our PRNG
    }
    SEGENV.aux0++;
    SEGENV.step = it;
  }

  uint16_t PRNG16 = SEGENV.aux1;

  for (unsigned i = 0; i < SEGENV.aux0; i++)
  {
    PRNG16 = (uint16_t)(PRNG16 * 2053) + 13849; // next 'random' number
    uint32_t p = (uint32_t)SEGLEN * (uint32_t)PRNG16;
    unsigned j = p >> 16;
    SEGMENT.setPixelColor(j, SEGMENT.color_from_palette(j, true, PALETTE_SOLID_WRAP, 0));
  }
}
static const char _data_FX_MODE_TWINKLE[] PROGMEM = "Twinkle@!,!;!,!;!;;m12=0"; //pixels


/*
 * Dissolve function
 */
void dissolve(uint32_t color) {
  unsigned dataSize = sizeof(uint32_t) * SEGLEN;
  if (!SEGENV.allocateData(dataSize)) FX_FALLBACK_STATIC; //allocation failed
  uint32_t* pixels = reinterpret_cast<uint32_t*>(SEGENV.data);

  if (SEGENV.call == 0) {
    for (unsigned i = 0; i < SEGLEN; i++) pixels[i] = SEGCOLOR(1);
    SEGENV.aux0 = 1;
  }

  for (unsigned j = 0; j <= SEGLEN / 15; j++) {
    if (hw_random8() <= SEGMENT.intensity) {
      for (size_t times = 0; times < 10; times++) { //attempt to spawn a new pixel 10 times
        unsigned i = hw_random16(SEGLEN);
        if (SEGENV.aux0) { //dissolve to primary/palette
          if (pixels[i] == SEGCOLOR(1)) {
            uint32_t c = color == SEGCOLOR(0) ? SEGMENT.color_from_palette(i, true, PALETTE_SOLID_WRAP, 0) : color;
            if (SEGMENT.check2 && c == SEGCOLOR(1)) c ^= 0x00000001;  // change the color slightly so the effect doesn't get stuck in Complete mode if color is same as bkg color
            pixels[i] = c;
            break; //only spawn 1 new pixel per frame
          }
        } else { //dissolve to secondary
          if (pixels[i] != SEGCOLOR(1)) {
            pixels[i] = SEGCOLOR(1);
            break;
          }
        }
      }
    }
  }
  unsigned incompletePixels = 0;
  for (unsigned i = 0; i < SEGLEN; i++) {
    SEGMENT.setPixelColor(i, pixels[i]); // fix for #4401
    if (SEGMENT.check2) {
      if (SEGENV.aux0) {
        if (pixels[i] == SEGCOLOR(1)) incompletePixels++;
      } else {
        if (pixels[i] != SEGCOLOR(1)) incompletePixels++;
      }
    }
  }

  if (SEGENV.step > (255 - SEGMENT.speed) + 15U) {
    SEGENV.aux0 = !SEGENV.aux0;
    SEGENV.step = 0;
  } else {
    if (SEGMENT.check2) {
      if (incompletePixels == 0)
        SEGENV.step++; // only advance step once all pixels have changed
    } else
      SEGENV.step++;
  }
}


/*
 * Blink several LEDs on and then off
 */
void mode_dissolve(void) {
  dissolve(SEGMENT.check1 ? SEGMENT.color_wheel(hw_random8()) : SEGCOLOR(0));
}
static const char _data_FX_MODE_DISSOLVE[] PROGMEM = "Dissolve@Repeat speed,Dissolve speed,,,,Random,Complete;!,!;!";


/*
 * Blink several LEDs on and then off in random colors
 */
void mode_dissolve_random(void) {
  dissolve(SEGMENT.color_wheel(hw_random8()));
}
static const char _data_FX_MODE_DISSOLVE_RANDOM[] PROGMEM = "Dissolve Rnd@Repeat speed,Dissolve speed;,!;!";

/*
 * Blinks one LED at a time.
 * Inspired by www.tweaking4all.com/hardware/arduino/adruino-led-strip-effects/
 */
void mode_sparkle(void) {
  if (!SEGMENT.check2) for (unsigned i = 0; i < SEGLEN; i++) {
    SEGMENT.setPixelColor(i, SEGMENT.color_from_palette(i, true, PALETTE_SOLID_WRAP, 1));
  }
  uint32_t cycleTime = 10 + (255 - SEGMENT.speed)*2;
  uint32_t it = strip.now / cycleTime;
  if (it != SEGENV.step)
  {
    SEGENV.aux0 = hw_random16(SEGLEN); // aux0 stores the random led index
    SEGENV.step = it;
  }

  SEGMENT.setPixelColor(SEGENV.aux0, SEGCOLOR(0));
}
static const char _data_FX_MODE_SPARKLE[] PROGMEM = "Sparkle@!,,,,,,Overlay;!,!;!;;m12=0";

/*
 * Lights all LEDs in the color. Flashes single col 1 pixels randomly. (List name: Sparkle Dark)
 * Inspired by www.tweaking4all.com/hardware/arduino/adruino-led-strip-effects/
 */
void mode_flash_sparkle(void) {
  if (!SEGMENT.check2) for (unsigned i = 0; i < SEGLEN; i++) {
    SEGMENT.setPixelColor(i, SEGMENT.color_from_palette(i, true, PALETTE_SOLID_WRAP, 0));
  }

  if (strip.now - SEGENV.aux0 > SEGENV.step) {
    if(hw_random8((255-SEGMENT.intensity) >> 4) == 0) {
      SEGMENT.setPixelColor(hw_random16(SEGLEN), SEGCOLOR(1)); //flash
    }
    SEGENV.step = strip.now;
    SEGENV.aux0 = 255-SEGMENT.speed;
  }
}
static const char _data_FX_MODE_FLASH_SPARKLE[] PROGMEM = "Sparkle Dark@!,!,,,,,Overlay;Bg,Fx;!;;m12=0";


/*
 * Like flash sparkle. With more flash.
 * Inspired by www.tweaking4all.com/hardware/arduino/adruino-led-strip-effects/
 */
void mode_hyper_sparkle(void) {
  if (!SEGMENT.check2) for (unsigned i = 0; i < SEGLEN; i++) {
    SEGMENT.setPixelColor(i, SEGMENT.color_from_palette(i, true, PALETTE_SOLID_WRAP, 0));
  }

  if (strip.now - SEGENV.aux0 > SEGENV.step) {
    if (hw_random8((255-SEGMENT.intensity) >> 4) == 0) {
      int len = max(1, (int)SEGLEN/3);
      for (int i = 0; i < len; i++) {
        SEGMENT.setPixelColor(hw_random16(SEGLEN), SEGCOLOR(1));
      }
    }
    SEGENV.step = strip.now;
    SEGENV.aux0 = 255-SEGMENT.speed;
  }
}
static const char _data_FX_MODE_HYPER_SPARKLE[] PROGMEM = "Sparkle+@!,!,,,,,Overlay;Bg,Fx;!;;m12=0";


/*
 * Strobe effect with different strobe count and pause, controlled by speed.
 */
void mode_multi_strobe(void) {
  for (unsigned i = 0; i < SEGLEN; i++) {
    SEGMENT.setPixelColor(i, SEGMENT.color_from_palette(i, true, PALETTE_SOLID_WRAP, 1));
  }

  SEGENV.aux0 = 50 + 20*(uint16_t)(255-SEGMENT.speed);
  unsigned count = 2 * ((SEGMENT.intensity / 10) + 1);
  if(SEGENV.aux1 < count) {
    if((SEGENV.aux1 & 1) == 0) {
      SEGMENT.fill(SEGCOLOR(0));
      SEGENV.aux0 = 15;
    } else {
      SEGENV.aux0 = 50;
    }
  }

  if (strip.now - SEGENV.aux0 > SEGENV.step) {
    SEGENV.aux1++;
    if (SEGENV.aux1 > count) SEGENV.aux1 = 0;
    SEGENV.step = strip.now;
  }
}
static const char _data_FX_MODE_MULTI_STROBE[] PROGMEM = "Strobe Mega@!,!;!,!;!;01";


/*
 * Android loading circle, refactored by @dedehai
 */
void mode_android(void) {
  if (!SEGENV.allocateData(sizeof(uint32_t))) FX_FALLBACK_STATIC;
  uint32_t* counter = reinterpret_cast<uint32_t*>(SEGENV.data);
  unsigned size = SEGENV.aux1 >> 1; // upper 15 bit
  unsigned shrinking = SEGENV.aux1 & 0x01; // lowest bit
  if(strip.now >= SEGENV.step) {
    SEGENV.step = strip.now + 3 + ((8 * (uint32_t)(255 - SEGMENT.speed)) / SEGLEN);
    if (size > (SEGMENT.intensity * SEGLEN) / 255)
      shrinking = 1;
    else if (size < 2)
      shrinking = 0;
    if (!shrinking) { // growing
      if ((*counter % 3) == 1)
        SEGENV.aux0++; // advance start position
      else
        size++;
    } else { // shrinking
      SEGENV.aux0++;
      if ((*counter % 3) != 1)
        size--;
    }
    SEGENV.aux1 = size << 1 | shrinking; // save back
    (*counter)++;
    if (SEGENV.aux0 >= SEGLEN) SEGENV.aux0 = 0;
  }
  uint32_t start = SEGENV.aux0;
  uint32_t end = (SEGENV.aux0 + size) % SEGLEN;
  for (unsigned i = 0; i < SEGLEN; i++) {
    if ((start < end && i >= start && i < end) || (start >= end && (i >= start || i < end)))
      SEGMENT.setPixelColor(i, SEGCOLOR(0));
    else
      SEGMENT.setPixelColor(i, SEGMENT.color_from_palette(i, true, PALETTE_SOLID_WRAP, 1));
  }
}
static const char _data_FX_MODE_ANDROID[] PROGMEM = "Android@!,Width;!,!;!;;m12=1"; //vertical

/*
 * color chase function.
 * color1 = background color
 * color2 and color3 = colors of two adjacent leds
 */
static void chase(uint32_t color1, uint32_t color2, uint32_t color3, bool do_palette) {
  uint16_t counter = strip.now * ((SEGMENT.speed >> 2) + 1);
  uint16_t a = (counter * SEGLEN) >> 16;

  bool chase_random = (SEGMENT.mode == FX_MODE_CHASE_RANDOM);
  if (chase_random) {
    if (a < SEGENV.step) //we hit the start again, choose new color for Chase random
    {
      SEGENV.aux1 = SEGENV.aux0; //store previous random color
      SEGENV.aux0 = get_random_wheel_index(SEGENV.aux0);
    }
    color1 = SEGMENT.color_wheel(SEGENV.aux0);
  }
  SEGENV.step = a;

  // Use intensity setting to vary chase up to 1/2 string length
  unsigned size = 1 + ((SEGMENT.intensity * SEGLEN) >> 10);

  uint16_t b = a + size; //"trail" of chase, filled with color1
  if (b > SEGLEN) b -= SEGLEN;
  uint16_t c = b + size;
  if (c > SEGLEN) c -= SEGLEN;

  //background
  if (do_palette)
  {
    for (unsigned i = 0; i < SEGLEN; i++) {
      SEGMENT.setPixelColor(i, SEGMENT.color_from_palette(i, true, PALETTE_SOLID_WRAP, 1));
    }
  } else SEGMENT.fill(color1);

  //if random, fill old background between a and end
  if (chase_random)
  {
    color1 = SEGMENT.color_wheel(SEGENV.aux1);
    for (unsigned i = a; i < SEGLEN; i++)
      SEGMENT.setPixelColor(i, color1);
  }

  //fill between points a and b with color2
  if (a < b)
  {
    for (unsigned i = a; i < b; i++)
      SEGMENT.setPixelColor(i, color2);
  } else {
    for (unsigned i = a; i < SEGLEN; i++) //fill until end
      SEGMENT.setPixelColor(i, color2);
    for (unsigned i = 0; i < b; i++) //fill from start until b
      SEGMENT.setPixelColor(i, color2);
  }

  //fill between points b and c with color2
  if (b < c)
  {
    for (unsigned i = b; i < c; i++)
      SEGMENT.setPixelColor(i, color3);
  } else {
    for (unsigned i = b; i < SEGLEN; i++) //fill until end
      SEGMENT.setPixelColor(i, color3);
    for (unsigned i = 0; i < c; i++) //fill from start until c
      SEGMENT.setPixelColor(i, color3);
  }
}


/*
 * Bicolor chase, more primary color.
 */
void mode_chase_color(void) {
  chase(SEGCOLOR(1), (SEGCOLOR(2)) ? SEGCOLOR(2) : SEGCOLOR(0), SEGCOLOR(0), true);
}
static const char _data_FX_MODE_CHASE_COLOR[] PROGMEM = "Chase@!,Width;!,!,!;!";


/*
 * Primary running followed by random color.
 */
void mode_chase_random(void) {
  chase(SEGCOLOR(1), (SEGCOLOR(2)) ? SEGCOLOR(2) : SEGCOLOR(0), SEGCOLOR(0), false);
}
static const char _data_FX_MODE_CHASE_RANDOM[] PROGMEM = "Chase Random@!,Width;!,,!;!";


/*
 * Primary, secondary running on rainbow.
 */
void mode_chase_rainbow(void) {
  unsigned color_sep = 256 / SEGLEN;
  if (color_sep == 0) color_sep = 1;                                           // correction for segments longer than 256 LEDs
  unsigned color_index = SEGENV.call & 0xFF;
  uint32_t color = SEGMENT.color_wheel(((SEGENV.step * color_sep) + color_index) & 0xFF);

  chase(color, SEGCOLOR(0), SEGCOLOR(1), false);
}
static const char _data_FX_MODE_CHASE_RAINBOW[] PROGMEM = "Chase Rainbow@!,Width;!,!;!";


/*
 * Primary running on rainbow.
 */
void mode_chase_rainbow_white(void) {
  uint16_t n = SEGENV.step;
  uint16_t m = (SEGENV.step + 1) % SEGLEN;
  uint32_t color2 = SEGMENT.color_wheel(((n * 256 / SEGLEN) + (SEGENV.call & 0xFF)) & 0xFF);
  uint32_t color3 = SEGMENT.color_wheel(((m * 256 / SEGLEN) + (SEGENV.call & 0xFF)) & 0xFF);

  chase(SEGCOLOR(0), color2, color3, false);
}
static const char _data_FX_MODE_CHASE_RAINBOW_WHITE[] PROGMEM = "Rainbow Runner@!,Size;Bg;!";


/*
 * Red - Amber - Green - Blue lights running
 */
void mode_colorful(void) {
  unsigned numColors = 4; //3, 4, or 5
  uint32_t cols[9]{0x00FF0000,0x00EEBB00,0x0000EE00,0x000077CC};
  if (SEGMENT.intensity > 160 || SEGMENT.palette) { //palette or color
    if (!SEGMENT.palette) {
      numColors = 3;
      for (size_t i = 0; i < 3; i++) cols[i] = SEGCOLOR(i);
    } else {
      unsigned fac = 80;
      if (SEGMENT.palette == 52) {numColors = 5; fac = 61;} //C9 2 has 5 colors
      for (size_t i = 0; i < numColors; i++) {
        cols[i] = SEGMENT.color_from_palette(i*fac, false, true, 255);
      }
    }
  } else if (SEGMENT.intensity < 80) //pastel (easter) colors
  {
    cols[0] = 0x00FF8040;
    cols[1] = 0x00E5D241;
    cols[2] = 0x0077FF77;
    cols[3] = 0x0077F0F0;
  }
  for (size_t i = numColors; i < numColors*2 -1U; i++) cols[i] = cols[i-numColors];

  uint32_t cycleTime = 50 + (8 * (uint32_t)(255 - SEGMENT.speed));
  uint32_t it = strip.now / cycleTime;
  if (it != SEGENV.step)
  {
    if (SEGMENT.speed > 0) SEGENV.aux0++;
    if (SEGENV.aux0 >= numColors) SEGENV.aux0 = 0;
    SEGENV.step = it;
  }

  for (unsigned i = 0; i < SEGLEN; i+= numColors)
  {
    for (unsigned j = 0; j < numColors; j++) SEGMENT.setPixelColor(i + j, cols[SEGENV.aux0 + j]);
  }
}
static const char _data_FX_MODE_COLORFUL[] PROGMEM = "Colorful@!,Saturation;1,2,3;!";


/*
 * Emulates a traffic light.
 */
void mode_traffic_light(void) {
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;
  for (unsigned i=0; i < SEGLEN; i++)
    SEGMENT.setPixelColor(i, SEGMENT.color_from_palette(i, true, PALETTE_SOLID_WRAP, 1));
  uint32_t mdelay = 500;
  for (unsigned i = 0; i < SEGLEN-2 ; i+=3)
  {
    switch (SEGENV.aux0)
    {
      case 0: SEGMENT.setPixelColor(i, 0x00FF0000); mdelay = 150 + (100 * (uint32_t)(255 - SEGMENT.speed));break;
      case 1: SEGMENT.setPixelColor(i, 0x00FF0000); mdelay = 150 + (20 * (uint32_t)(255 - SEGMENT.speed)); SEGMENT.setPixelColor(i+1, 0x00EECC00); break;
      case 2: SEGMENT.setPixelColor(i+2, 0x0000FF00); mdelay = 150 + (100 * (uint32_t)(255 - SEGMENT.speed));break;
      case 3: SEGMENT.setPixelColor(i+1, gamma32inv(0x00EECC00)); mdelay = 150 + (20 * (uint32_t)(255 - SEGMENT.speed));break; // gamma inversion to restore original pre 16.0 looks
    }
  }

  if (strip.now - SEGENV.step > mdelay)
  {
    SEGENV.aux0++;
    if (SEGENV.aux0 == 1 && SEGMENT.intensity > 140) SEGENV.aux0 = 2; //skip Red + Amber, to get US-style sequence
    if (SEGENV.aux0 > 3) SEGENV.aux0 = 0;
    SEGENV.step = strip.now;
  }
}
static const char _data_FX_MODE_TRAFFIC_LIGHT[] PROGMEM = "Traffic Light@!,US style;,!;!";


/*
 * Sec flashes running on prim.
 */
#define FLASH_COUNT 4
void mode_chase_flash(void) {
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;
  unsigned now = strip.now; // save time for delay calculation
  bool advance = true;
  unsigned flash_step = SEGENV.aux1 % ((FLASH_COUNT * 2) + 1);
  if (now < SEGENV.step)
    advance = false; // limit update rate but render every frame for smooth transitions
  else
    SEGENV.aux1++;

  for (unsigned i = 0; i < SEGLEN; i++) {
    SEGMENT.setPixelColor(i, SEGMENT.color_from_palette(i, true, PALETTE_SOLID_WRAP, 0));
  }
  unsigned index = SEGENV.aux0;
  unsigned n = index;
  unsigned m = (index + 1) % SEGLEN;

  unsigned delay = 10 + ((30 * (uint16_t)(255 - SEGMENT.speed)) / SEGLEN);
  if(flash_step < (FLASH_COUNT * 2)) {
    if(flash_step % 2 == 0) {
      SEGMENT.setPixelColor( n, SEGCOLOR(1));
      SEGMENT.setPixelColor( m, SEGCOLOR(1));
      delay = 20;
    } else {
      delay = 30;
    }
  } else if (advance) {
    SEGENV.aux0 = m; // advance to next position
  }
  if (advance)
    SEGENV.step = now + delay; // set next update time
}
static const char _data_FX_MODE_CHASE_FLASH[] PROGMEM = "Chase Flash@!;Bg,Fx;!";


/*
 * Prim flashes running, followed by random color.
 */
void mode_chase_flash_random(void) {
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;
  unsigned now = strip.now; // save time for delay calculation
  bool advance = true;
  if (now < SEGENV.step) {
    SEGENV.call--; // revert increment to skip moving the animation forward and just render the same frame again
    advance = false;
  }
  unsigned flash_step = SEGENV.call % ((FLASH_COUNT * 2) + 1);

  for (int i = 0; i < SEGENV.aux1; i++) {
    SEGMENT.setPixelColor(i, SEGMENT.color_wheel(SEGENV.aux0));
  }

  unsigned delay = 1 + ((10 * (uint16_t)(255 - SEGMENT.speed)) / SEGLEN);
  if(flash_step < (FLASH_COUNT * 2)) {
    unsigned n = SEGENV.aux1;
    unsigned m = (SEGENV.aux1 + 1) % SEGLEN;
    if(flash_step % 2 == 0) {
      SEGMENT.setPixelColor( n, SEGCOLOR(0));
      SEGMENT.setPixelColor( m, SEGCOLOR(0));
      delay = 20;
    } else {
      SEGMENT.setPixelColor( n, SEGMENT.color_wheel(SEGENV.aux0));
      SEGMENT.setPixelColor( m, SEGCOLOR(1));
      delay = 30;
    }
  } else if (advance) {
    SEGENV.aux1 = (SEGENV.aux1 + 1) % SEGLEN;

    if (SEGENV.aux1 == 0) {
      SEGENV.aux0 = get_random_wheel_index(SEGENV.aux0);
    }
  }
  if (advance)
    SEGENV.step = now + delay; // set next update time
}
static const char _data_FX_MODE_CHASE_FLASH_RANDOM[] PROGMEM = "Chase Flash Rnd@!;!,!;!";


/*
 * Alternating color/sec pixels running.
 */
void mode_running_color(void) {
  running(SEGCOLOR(0), SEGCOLOR(1));
}
static const char _data_FX_MODE_RUNNING_COLOR[] PROGMEM = "Chase 2@!,Width;!,!;!";


/*
 * Random colored pixels running. ("Stream")
 */
void mode_running_random(void) {
  uint32_t cycleTime = 25 + (3 * (uint32_t)(255 - SEGMENT.speed));
  uint32_t it = strip.now / cycleTime;
  if (SEGENV.call == 0) SEGENV.aux0 = hw_random(); // random seed for PRNG on start

  unsigned zoneSize = ((255-SEGMENT.intensity) >> 4) +1;
  uint16_t PRNG16 = SEGENV.aux0;

  unsigned z = it % zoneSize;
  bool nzone = (!z && it != SEGENV.aux1);
  for (int i=SEGLEN-1; i >= 0; i--) {
    if (nzone || z >= zoneSize) {
      unsigned lastrand = PRNG16 >> 8;
      int16_t diff = 0;
      while (abs(diff) < 42) { // make sure the difference between adjacent colors is big enough
        PRNG16 = (uint16_t)(PRNG16 * 2053) + 13849; // next zone, next 'random' number
        diff = (PRNG16 >> 8) - lastrand;
      }
      if (nzone) {
        SEGENV.aux0 = PRNG16; // save next starting seed
        nzone = false;
      }
      z = 0;
    }
    SEGMENT.setPixelColor(i, SEGMENT.color_wheel(PRNG16 >> 8));
    z++;
  }

  SEGENV.aux1 = it;
}
static const char _data_FX_MODE_RUNNING_RANDOM[] PROGMEM = "Stream@!,Zone size;;!";


/*
 * K.I.T.T.
 */
void mode_larson_scanner(void) {
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;

  const unsigned speed  = FRAMETIME * map(SEGMENT.speed, 0, 255, 96, 2); // map into useful range
  const unsigned pixels = SEGLEN / speed; // how many pixels to advance per frame

  SEGMENT.fade_out(255-SEGMENT.intensity);

  if (SEGENV.step > strip.now) return;  // we have a pause

  unsigned index = SEGENV.aux1 + pixels;
  // are we slow enough to use frames per pixel?
  if (pixels == 0) {
    const unsigned frames = speed / SEGLEN; // how many frames per 1 pixel
    if (SEGENV.step++ < frames) return;
    SEGENV.step = 0;
    index++;
  }

  if (index > SEGLEN) {

    SEGENV.aux0 = !SEGENV.aux0; // change direction
    SEGENV.aux1 = 0;            // reset position
    // set delay
    if (SEGENV.aux0 || SEGMENT.check2) SEGENV.step = strip.now + SEGMENT.custom1 * 25; // multiply by 25ms
    else SEGENV.step = 0;

  } else {

    // paint as many pixels as needed
    for (unsigned i = SEGENV.aux1; i < index; i++) {
      unsigned j = (SEGENV.aux0) ? i : SEGLEN - 1 - i;
      uint32_t c = SEGMENT.color_from_palette(j, true, PALETTE_SOLID_WRAP, 0);
      SEGMENT.setPixelColor(j, c);
      if (SEGMENT.check1) {
        SEGMENT.setPixelColor(SEGLEN - 1 - j, SEGCOLOR(2) ? SEGCOLOR(2) : c);
      }
    }
    SEGENV.aux1 = index;
  }
}
static const char _data_FX_MODE_LARSON_SCANNER[] PROGMEM = "Scanner@!,Trail,Delay,,,Dual,Bi-delay;!,!,!;!;;m12=0,c1=0";

/*
 * Creates two Larson scanners moving in opposite directions
 * Custom mode by Keith Lord: https://github.com/kitesurfer1404/WS2812FX/blob/master/src/custom/DualLarson.h
 */
void mode_dual_larson_scanner(void){
  SEGMENT.check1 = true;
  mode_larson_scanner();
}
static const char _data_FX_MODE_DUAL_LARSON_SCANNER[] PROGMEM = "Scanner Dual@!,Trail,Delay,,,Dual,Bi-delay;!,!,!;!;;m12=0,c1=0";

/*
 * Firing comets from one end. "Lighthouse"
 */
void mode_comet(void) {
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;
  unsigned counter = (strip.now * ((SEGMENT.speed >>2) +1)) & 0xFFFF;
  unsigned index = (counter * SEGLEN) >> 16;
  if (SEGENV.call == 0) SEGENV.aux0 = index;

  SEGMENT.fade_out(SEGMENT.intensity);

  SEGMENT.setPixelColor( index, SEGMENT.color_from_palette(index, true, PALETTE_SOLID_WRAP, 0));
  if (index > SEGENV.aux0) {
    for (unsigned i = SEGENV.aux0; i < index ; i++) {
       SEGMENT.setPixelColor( i, SEGMENT.color_from_palette(i, true, PALETTE_SOLID_WRAP, 0));
    }
  } else if (index < SEGENV.aux0 && index < 10) {
    for (unsigned i = 0; i < index ; i++) {
       SEGMENT.setPixelColor( i, SEGMENT.color_from_palette(i, true, PALETTE_SOLID_WRAP, 0));
    }
  }
  SEGENV.aux0 = index++;
}
static const char _data_FX_MODE_COMET[] PROGMEM = "Lighthouse@!,Fade rate;!,!;!";

/*
 * Fireworks function.
 */
void mode_fireworks() {
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;
  const uint16_t width  = SEGMENT.is2D() ? SEG_W : SEGLEN;
  const uint16_t height = SEG_H;

  if (SEGENV.call == 0) {
    SEGENV.aux0 = UINT16_MAX;
    SEGENV.aux1 = UINT16_MAX;
  }
  SEGMENT.fade_out(128);

  uint8_t x = SEGENV.aux0%width, y = SEGENV.aux0/width; // 2D coordinates stored in upper and lower byte
  if (!SEGENV.step) {
    // fireworks mode (blur flares)
    bool valid1 = (SEGENV.aux0 < width*height);
    bool valid2 = (SEGENV.aux1 < width*height);
    uint32_t sv1 = 0, sv2 = 0;
    if (valid1) sv1 = SEGMENT.is2D() ? SEGMENT.getPixelColorXY(x, y) : SEGMENT.getPixelColor(SEGENV.aux0); // get spark color
    if (valid2) sv2 = SEGMENT.is2D() ? SEGMENT.getPixelColorXY(x, y) : SEGMENT.getPixelColor(SEGENV.aux1);
    SEGMENT.blur(16); // used in mode_rain()
    if (valid1) { if (SEGMENT.is2D()) SEGMENT.setPixelColorXY(x, y, sv1); else SEGMENT.setPixelColor(SEGENV.aux0, sv1); } // restore spark color after blur
    if (valid2) { if (SEGMENT.is2D()) SEGMENT.setPixelColorXY(x, y, sv2); else SEGMENT.setPixelColor(SEGENV.aux1, sv2); } // restore old spark color after blur
  }

  for (int i=0; i<max(1, width/20); i++) {
    if (hw_random8(129 - (SEGMENT.intensity >> 1)) == 0) {
      uint16_t index = hw_random16(width*height);
      x = index % width;
      y = index / width;
      uint32_t col = SEGMENT.color_from_palette(hw_random8(), false, false, 0);
      if (SEGMENT.is2D()) SEGMENT.setPixelColorXY(x, y, col);
      else                SEGMENT.setPixelColor(index, col);
      SEGENV.aux1 = SEGENV.aux0;  // old spark
      SEGENV.aux0 = index;        // remember where spark occurred
    }
  }
}
static const char _data_FX_MODE_FIREWORKS[] PROGMEM = "Fireworks@,Frequency;!,!;!;12;ix=192,pal=11";

//Twinkling LEDs running. Inspired by https://github.com/kitesurfer1404/WS2812FX/blob/master/src/custom/Rain.h
void mode_rain() {
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;
  const unsigned width  = SEG_W;
  const unsigned height = SEG_H;
  SEGENV.step += FRAMETIME;
  if (SEGENV.call && SEGENV.step > SPEED_FORMULA_L) {
    SEGENV.step = 1;
    if (SEGMENT.is2D()) {
      //uint32_t ctemp[width];
      //for (int i = 0; i<width; i++) ctemp[i] = SEGMENT.getPixelColorXY(i, height-1);
      SEGMENT.move(6, 1, true);  // move all pixels down
      //for (int i = 0; i<width; i++) SEGMENT.setPixelColorXY(i, 0, ctemp[i]); // wrap around
      SEGENV.aux0 = (SEGENV.aux0 % width) + (SEGENV.aux0 / width + 1) * width;
      SEGENV.aux1 = (SEGENV.aux1 % width) + (SEGENV.aux1 / width + 1) * width;
    } else {
      //shift all leds left
      uint32_t ctemp = SEGMENT.getPixelColor(0);
      for (unsigned i = 0; i < SEGLEN - 1; i++) {
        SEGMENT.setPixelColor(i, SEGMENT.getPixelColor(i+1));
      }
      SEGMENT.setPixelColor(SEGLEN -1, ctemp); // wrap around
      SEGENV.aux0++;  // increase spark index
      SEGENV.aux1++;
    }
    if (SEGENV.aux0 == 0) SEGENV.aux0 = UINT16_MAX; // reset previous spark position
    if (SEGENV.aux1 == 0) SEGENV.aux0 = UINT16_MAX; // reset previous spark position
    if (SEGENV.aux0 >= width*height) SEGENV.aux0 = 0;     // ignore
    if (SEGENV.aux1 >= width*height) SEGENV.aux1 = 0;
  }
  mode_fireworks();
}
static const char _data_FX_MODE_RAIN[] PROGMEM = "Rain@!,Spawning rate;!,!;!;12;ix=128,pal=0";

/*
 * Fire flicker function
 */
void mode_fire_flicker(void) {
  uint32_t cycleTime = 40 + (255 - SEGMENT.speed);
  uint32_t it = strip.now / cycleTime;
  if (SEGENV.step == it) return;

  byte w = (SEGCOLOR(0) >> 24);
  byte r = (SEGCOLOR(0) >> 16);
  byte g = (SEGCOLOR(0) >>  8);
  byte b = (SEGCOLOR(0)      );
  byte lum = (SEGMENT.palette == 0) ? MAX(w, MAX(r, MAX(g, b))) : 255;
  lum /= (((256-SEGMENT.intensity)/16)+1);
  for (unsigned i = 0; i < SEGLEN; i++) {
    byte flicker = hw_random8(lum);
    if (SEGMENT.palette == 0) {
      SEGMENT.setPixelColor(i, MAX(r - flicker, 0), MAX(g - flicker, 0), MAX(b - flicker, 0), MAX(w - flicker, 0));
    } else {
      SEGMENT.setPixelColor(i, SEGMENT.color_from_palette(i, true, PALETTE_SOLID_WRAP, 0, 255 - flicker));
    }
  }

  SEGENV.step = it;
}
static const char _data_FX_MODE_FIRE_FLICKER[] PROGMEM = "Fire Flicker@!,!;!;!;01";


/*
 * Gradient run base function
 */
void gradient_base(bool loading) {
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;
  uint16_t counter = strip.now * ((SEGMENT.speed >> 2) + 1);
  uint16_t pp = (counter * SEGLEN) >> 16;
  if (SEGENV.call == 0) pp = 0;
  int val; //0 = sec 1 = pri
  int brd = 1 + loading ? SEGMENT.intensity/2 : SEGMENT.intensity/4;
  //if (brd < 1) brd = 1;
  int p1 = pp-SEGLEN;
  int p2 = pp+SEGLEN;

  for (int i = 0; i < (int)SEGLEN; i++) {
    if (loading) {
      val = abs(((i>pp) ? p2:pp) - i);
    } else {
      val = min(abs(pp-i),min(abs(p1-i),abs(p2-i)));
    }
    val = (brd > val) ? (val * 255) / brd : 255;
    SEGMENT.setPixelColor(i, color_blend(SEGCOLOR(0), SEGMENT.color_from_palette(i, true, PALETTE_SOLID_WRAP, 1), uint8_t(val)));
  }
}


/*
 * Gradient run
 */
void mode_gradient(void) {
  gradient_base(false);
}
static const char _data_FX_MODE_GRADIENT[] PROGMEM = "Gradient@!,Spread;!,!;!;;ix=16";


/*
 * Gradient run with hard transition
 */
void mode_loading(void) {
  gradient_base(true);
}
static const char _data_FX_MODE_LOADING[] PROGMEM = "Loading@!,Fade;!,!;!;;ix=16";

/*
 * Two dots running
 */
void mode_two_dots() {
 if (SEGLEN <= 1) FX_FALLBACK_STATIC;
  unsigned delay = 1 + (FRAMETIME<<3) / SEGLEN;  // longer segments should change faster
  uint32_t it = strip.now / map(SEGMENT.speed, 0, 255, delay<<4, delay);
  unsigned offset = it % SEGLEN;
  unsigned width = ((SEGLEN*(SEGMENT.intensity+1))>>9); //max width is half the strip
  if (!width) width = 1;
  if (!SEGMENT.check2) SEGMENT.fill(SEGCOLOR(2));
  const uint32_t color1 = SEGCOLOR(0);
  const uint32_t color2 = (SEGCOLOR(1) == SEGCOLOR(2)) ? color1 : SEGCOLOR(1);
  for (unsigned i = 0; i < width; i++) {
    unsigned indexR = (offset + i) % SEGLEN;
    unsigned indexB = (offset + i + (SEGLEN>>1)) % SEGLEN;
    SEGMENT.setPixelColor(indexR, color1);
    SEGMENT.setPixelColor(indexB, color2);
  }
}
static const char _data_FX_MODE_TWO_DOTS[] PROGMEM = "Two Dots@!,Dot size,,,,,Overlay;1,2,Bg;!";


/*
 * Fairy, inspired by https://www.youtube.com/watch?v=zeOw5MZWq24
 */
//4 bytes
typedef struct Flasher {
  uint16_t stateStart;
  uint8_t stateDur;
  bool stateOn;
} flasher;

#define FLASHERS_PER_ZONE 6
#define MAX_SHIMMER 92

void mode_fairy() {
  //set every pixel to a 'random' color from palette (using seed so it doesn't change between frames)
  uint16_t PRNG16 = 5100 + strip.getCurrSegmentId();
  for (unsigned i = 0; i < SEGLEN; i++) {
    PRNG16 = (uint16_t)(PRNG16 * 2053) + 1384; //next 'random' number
    SEGMENT.setPixelColor(i, SEGMENT.color_from_palette(PRNG16 >> 8, false, false, 0));
  }

  //amount of flasher pixels depending on intensity (0: none, 255: every LED)
  if (SEGMENT.intensity == 0) return;
  unsigned flasherDistance = ((255 - SEGMENT.intensity) / 28) +1; //1-10
  unsigned numFlashers = (SEGLEN / flasherDistance) +1;

  unsigned dataSize = sizeof(flasher) * numFlashers;
  if (!SEGENV.allocateData(dataSize)) return; //allocation failed
  Flasher* flashers = reinterpret_cast<Flasher*>(SEGENV.data);
  unsigned now16 = strip.now & 0xFFFF;

  //Up to 11 flashers in one brightness zone, afterwards a new zone for every 6 flashers
  unsigned zones = numFlashers/FLASHERS_PER_ZONE;
  if (!zones) zones = 1;
  unsigned flashersInZone = numFlashers/zones;
  uint8_t flasherBri[FLASHERS_PER_ZONE*2 -1];

  for (unsigned z = 0; z < zones; z++) {
    unsigned flasherBriSum = 0;
    unsigned firstFlasher = z*flashersInZone;
    if (z == zones-1) flashersInZone = numFlashers-(flashersInZone*(zones-1));

    for (unsigned f = firstFlasher; f < firstFlasher + flashersInZone; f++) {
      unsigned stateTime = uint16_t(now16 - flashers[f].stateStart);
      //random on/off time reached, switch state
      if (stateTime > flashers[f].stateDur * 10) {
        flashers[f].stateOn = !flashers[f].stateOn;
        if (flashers[f].stateOn) {
          flashers[f].stateDur = 12 + hw_random8(12 + ((255 - SEGMENT.speed) >> 2)); //*10, 250ms to 1250ms
        } else {
          flashers[f].stateDur = 20 + hw_random8(6 + ((255 - SEGMENT.speed) >> 2)); //*10, 250ms to 1250ms
        }
        //flashers[f].stateDur = 51 + hw_random8(2 + ((255 - SEGMENT.speed) >> 1));
        flashers[f].stateStart = now16;
        if (stateTime < 255) {
          flashers[f].stateStart -= 255 -stateTime; //start early to get correct bri
          flashers[f].stateDur += 26 - stateTime/10;
          stateTime = 255 - stateTime;
        } else {
          stateTime = 0;
        }
      }
      if (stateTime > 255) stateTime = 255; //for flasher brightness calculation, fades in first 255 ms of state
      //flasherBri[f - firstFlasher] = (flashers[f].stateOn) ? 255-SEGMENT.gamma8((510 - stateTime) >> 1) : SEGMENT.gamma8((510 - stateTime) >> 1);
      flasherBri[f - firstFlasher] = (flashers[f].stateOn) ? stateTime : 255 - (stateTime >> 0);
      flasherBriSum += flasherBri[f - firstFlasher];
    }
    //dim factor, to create "shimmer" as other pixels get less voltage if a lot of flashers are on
    unsigned avgFlasherBri = flasherBriSum / flashersInZone;
    unsigned globalPeakBri = 255 - ((avgFlasherBri * MAX_SHIMMER) >> 8); //183-255, suitable for 1/5th of LEDs flashers

    for (unsigned f = firstFlasher; f < firstFlasher + flashersInZone; f++) {
      uint8_t bri = (flasherBri[f - firstFlasher] * globalPeakBri) / 255;
      PRNG16 = (uint16_t)(PRNG16 * 2053) + 1384; //next 'random' number
      unsigned flasherPos = f*flasherDistance;
      SEGMENT.setPixelColor(flasherPos, color_blend(SEGCOLOR(1), SEGMENT.color_from_palette(PRNG16 >> 8, false, false, 0), bri));
      for (unsigned i = flasherPos+1; i < flasherPos+flasherDistance && i < SEGLEN; i++) {
        PRNG16 = (uint16_t)(PRNG16 * 2053) + 1384; //next 'random' number
        SEGMENT.setPixelColor(i, SEGMENT.color_from_palette(PRNG16 >> 8, false, false, 0, globalPeakBri));
      }
    }
  }
}
static const char _data_FX_MODE_FAIRY[] PROGMEM = "Fairy@!,# of flashers;!,!;!";


/*
 * Fairytwinkle. Like Colortwinkle, but starting from all lit and not relying on strip.getPixelColor
 * Warning: Uses 4 bytes of segment data per pixel
 */
void mode_fairytwinkle() {
  unsigned dataSize = sizeof(flasher) * SEGLEN;
  if (!SEGENV.allocateData(dataSize)) FX_FALLBACK_STATIC; //allocation failed
  Flasher* flashers = reinterpret_cast<Flasher*>(SEGENV.data);
  unsigned now16 = strip.now & 0xFFFF;
  uint16_t PRNG16 = 5100 + strip.getCurrSegmentId();

  unsigned riseFallTime = 400 + (255-SEGMENT.speed)*3;
  unsigned maxDur = riseFallTime/100 + ((255 - SEGMENT.intensity) >> 2) + 13 + ((255 - SEGMENT.intensity) >> 1);

  for (unsigned f = 0; f < SEGLEN; f++) {
    uint16_t stateTime = now16 - flashers[f].stateStart;
    //random on/off time reached, switch state
    if (stateTime > flashers[f].stateDur * 100) {
      flashers[f].stateOn = !flashers[f].stateOn;
      bool init = !flashers[f].stateDur;
      if (flashers[f].stateOn) {
        flashers[f].stateDur = riseFallTime/100 + ((255 - SEGMENT.intensity) >> 2) + hw_random8(12 + ((255 - SEGMENT.intensity) >> 1)) +1;
      } else {
        flashers[f].stateDur = riseFallTime/100 + hw_random8(3 + ((255 - SEGMENT.speed) >> 6)) +1;
      }
      flashers[f].stateStart = now16;
      stateTime = 0;
      if (init) {
        flashers[f].stateStart -= riseFallTime; //start lit
        flashers[f].stateDur = riseFallTime/100 + hw_random8(12 + ((255 - SEGMENT.intensity) >> 1)) +5; //fire up a little quicker
        stateTime = riseFallTime;
      }
    }
    if (flashers[f].stateOn && flashers[f].stateDur > maxDur) flashers[f].stateDur = maxDur; //react more quickly on intensity change
    if (stateTime > riseFallTime) stateTime = riseFallTime; //for flasher brightness calculation, fades in first 255 ms of state
    unsigned fadeprog = 255 - ((stateTime * 255) / riseFallTime);
    uint8_t flasherBri = (flashers[f].stateOn) ? 255-gamma8(fadeprog) : gamma8(fadeprog);
    unsigned lastR = PRNG16;
    unsigned diff = 0;
    while (diff < 0x4000) { //make sure colors of two adjacent LEDs differ enough
      PRNG16 = (uint16_t)(PRNG16 * 2053) + 1384; //next 'random' number
      diff = (PRNG16 > lastR) ? PRNG16 - lastR : lastR - PRNG16;
    }
    SEGMENT.setPixelColor(f, color_blend(SEGCOLOR(1), SEGMENT.color_from_palette(PRNG16 >> 8, false, false, 0), flasherBri));
  }
}
static const char _data_FX_MODE_FAIRYTWINKLE[] PROGMEM = "Fairytwinkle@!,!;!,!;!;;m12=0"; //pixels


/*
 * Tricolor chase function
 */
void tricolor_chase(uint32_t color1, uint32_t color2) {
  uint32_t cycleTime = 50 + ((255 - SEGMENT.speed)<<1);
  uint32_t it = strip.now / cycleTime;  // iterator
  unsigned width = (1 + (SEGMENT.intensity>>4)); // value of 1-16 for each colour
  unsigned index = it % (width*3);

  for (unsigned i = 0; i < SEGLEN; i++, index++) {
    if (index > (width*3)-1) index = 0;

    uint32_t color = color1;
    if (index > (width<<1)-1) color = SEGMENT.color_from_palette(i, true, PALETTE_SOLID_WRAP, 1);
    else if (index > width-1) color = color2;

    SEGMENT.setPixelColor(SEGLEN - i -1, color);
  }
}


/*
 * Tricolor chase mode
 */
void mode_tricolor_chase(void) {
  tricolor_chase(SEGCOLOR(2), SEGCOLOR(0));
}
static const char _data_FX_MODE_TRICOLOR_CHASE[] PROGMEM = "Chase 3@!,Size;1,2,3;!";


/*
 * ICU mode
 */
void mode_icu(void) {
  // states: 0 = pause1, 1 = blink, 2 = pause2, 3 = move

  uint16_t now = strip.now; // save time for delay calculation, use low16 bits only
  unsigned dest = SEGENV.aux1;
  unsigned space = (SEGMENT.intensity >> 3) +2;
  uint16_t state = SEGENV.step >> 16; // upper bytes of step store current state
  uint16_t nextUpdate = SEGENV.step & 0xFFFF; // lower bytes store time for next update

  byte pindex = map(dest, 0, SEGLEN-SEGLEN/space, 0, 255);
  uint32_t col = SEGMENT.color_from_palette(pindex, false, false, 0);
  uint32_t bgcol = SEGMENT.check2 ? BLACK : SEGCOLOR(1);
  SEGMENT.fill(bgcol); // apply background color or clear
  // draw eyes if not blinking
  if (state != 1) {
    SEGMENT.setPixelColor(dest, col);
    SEGMENT.setPixelColor(dest + SEGLEN/space, col);
    // render next position if moving
    if (state == 3) {
      if(SEGENV.aux0 > SEGENV.aux1) {
        dest++;
      } else if (SEGENV.aux0 < SEGENV.aux1) {
        dest--;
      }
      SEGMENT.setPixelColor(dest, col);
      SEGMENT.setPixelColor(dest + SEGLEN/space, col);
    }
  }

  // update state
  if ((int16_t)(now - nextUpdate) >= 0) { // time to update, cast to int to handle wraparound properly
    switch (state) {
      case 0: // pause part 1
        // first pause part finished, blink or pause some more
        state++;
        if(hw_random8(6) == 0) { // blink once in a while
          nextUpdate = uint16_t(now + 200);
          break;
        }
        // fall through if not blinking
      case 1: // blink
        // not blinking or finished blinking -> pause part 2
        nextUpdate = uint16_t(now + 500 + hw_random16(1000));
        state++;
        break;
      case 2: // pause part 2
        // pause finished, move
        SEGENV.aux0 = hw_random16(SEGLEN-SEGLEN/space); // choose a new destination
        nextUpdate = now;
        state++;
        break;
      default: // move (state 3)
        SEGENV.aux1 = dest; // update destination to moved position
        nextUpdate = uint16_t(now + SPEED_FORMULA_L);
        if (SEGENV.aux0 == dest) {
          // reached destination
          nextUpdate = uint16_t(now + 500 + hw_random16(1000));
          state = 0;
        }
        break;
    }
  }

  // use upper bits of SEGENV.step to store current state, lower bits for next update time
  SEGENV.step = (state << 16) | nextUpdate;
}
static const char _data_FX_MODE_ICU[] PROGMEM = "ICU@!,!,,,,,Overlay;!,!;!";


/*
 * Custom mode by Aircoookie. Color Wipe, but with 3 colors
 */
void mode_tricolor_wipe(void) {
  uint32_t cycleTime = 1000 + (255 - SEGMENT.speed)*200;
  uint32_t perc = strip.now % cycleTime;
  unsigned prog = (perc * 65535) / cycleTime;
  unsigned ledIndex = (prog * SEGLEN * 3) >> 16;
  unsigned ledOffset = ledIndex;

  for (unsigned i = 0; i < SEGLEN; i++)
  {
    SEGMENT.setPixelColor(i, SEGMENT.color_from_palette(i, true, PALETTE_SOLID_WRAP, 2));
  }

  if(ledIndex < SEGLEN) { //wipe from 0 to 1
    for (unsigned i = 0; i < SEGLEN; i++)
    {
      SEGMENT.setPixelColor(i, (i > ledOffset)? SEGCOLOR(0) : SEGCOLOR(1));
    }
  } else if (ledIndex < SEGLEN*2) { //wipe from 1 to 2
    ledOffset = ledIndex - SEGLEN;
    for (unsigned i = ledOffset +1; i < SEGLEN; i++)
    {
      SEGMENT.setPixelColor(i, SEGCOLOR(1));
    }
  } else //wipe from 2 to 0
  {
    ledOffset = ledIndex - SEGLEN*2;
    for (unsigned i = 0; i <= ledOffset; i++)
    {
      SEGMENT.setPixelColor(i, SEGCOLOR(0));
    }
  }
}
static const char _data_FX_MODE_TRICOLOR_WIPE[] PROGMEM = "Tri Wipe@!;1,2,3;!";


/*
 * Fades between 3 colors
 * Custom mode by Keith Lord: https://github.com/kitesurfer1404/WS2812FX/blob/master/src/custom/TriFade.h
 * Modified by Aircoookie
 */
void mode_tricolor_fade(void) {
  uint16_t counter = strip.now * ((SEGMENT.speed >> 3) +1);
  uint32_t prog = (counter * 768) >> 16;

  uint32_t color1 = 0, color2 = 0;
  unsigned stage = 0;

  if(prog < 256) {
    color1 = SEGCOLOR(0);
    color2 = SEGCOLOR(1);
    stage = 0;
  } else if(prog < 512) {
    color1 = SEGCOLOR(1);
    color2 = SEGCOLOR(2);
    stage = 1;
  } else {
    color1 = SEGCOLOR(2);
    color2 = SEGCOLOR(0);
    stage = 2;
  }

  byte stp = prog; // % 256
  for (unsigned i = 0; i < SEGLEN; i++) {
    uint32_t color;
    if (stage == 2) {
      color = color_blend(SEGMENT.color_from_palette(i, true, PALETTE_SOLID_WRAP, 2), color2, stp);
    } else if (stage == 1) {
      color = color_blend(color1, SEGMENT.color_from_palette(i, true, PALETTE_SOLID_WRAP, 2), stp);
    } else {
      color = color_blend(color1, color2, stp);
    }
    SEGMENT.setPixelColor(i, color);
  }
}
static const char _data_FX_MODE_TRICOLOR_FADE[] PROGMEM = "Tri Fade@!;1,2,3;!";

/*
 * Creates random comets
 * Custom mode by Keith Lord: https://github.com/kitesurfer1404/WS2812FX/blob/master/src/custom/MultiComet.h
 */
#define MAX_COMETS 8
void mode_multi_comet(void) {
  uint32_t cycleTime = 10 + (uint32_t)(255 - SEGMENT.speed);
  uint32_t it = strip.now / cycleTime;
  if (SEGENV.step == it) return;
  if (!SEGENV.allocateData(sizeof(uint16_t) * MAX_COMETS)) FX_FALLBACK_STATIC; //allocation failed

  SEGMENT.fade_out(SEGMENT.intensity/2 + 128);

  uint16_t* comets = reinterpret_cast<uint16_t*>(SEGENV.data);

  for (unsigned i=0; i < MAX_COMETS; i++) {
    if(comets[i] < SEGLEN) {
      unsigned index = comets[i];
      if (SEGCOLOR(2) != 0)
      {
        SEGMENT.setPixelColor(index, i % 2 ? SEGMENT.color_from_palette(index, true, PALETTE_SOLID_WRAP, 0) : SEGCOLOR(2));
      } else
      {
        SEGMENT.setPixelColor(index, SEGMENT.color_from_palette(index, true, PALETTE_SOLID_WRAP, 0));
      }
      comets[i]++;
    } else {
      if(!hw_random16(SEGLEN)) {
        comets[i] = 0;
      }
    }
  }

  SEGENV.step = it;
}
static const char _data_FX_MODE_MULTI_COMET[] PROGMEM = "Multi Comet@!,Fade;!,!;!;1";
#undef MAX_COMETS

/*
 * Running random pixels ("Stream 2")
 * Custom mode by Keith Lord: https://github.com/kitesurfer1404/WS2812FX/blob/master/src/custom/RandomChase.h
 */
void mode_random_chase(void) {
  if (SEGENV.call == 0) {
    SEGENV.step = RGBW32(prng.random8(), prng.random8(), prng.random8(), 0);
    SEGENV.aux0 = prng.random16();
  }
  unsigned prevSeed = prng.getSeed(); // save seed so we can restore it at the end of the function
  uint32_t cycleTime = 25 + (3 * (uint32_t)(255 - SEGMENT.speed));
  uint32_t it = strip.now / cycleTime;
  uint32_t color = SEGENV.step;
  prng.setSeed(SEGENV.aux0);

  for (int i = SEGLEN -1; i >= 0; i--) {
    uint8_t r = prng.random8(6) != 0 ? (color >> 16 & 0xFF) : prng.random8();
    uint8_t g = prng.random8(6) != 0 ? (color >> 8  & 0xFF) : prng.random8();
    uint8_t b = prng.random8(6) != 0 ? (color       & 0xFF) : prng.random8();
    color = RGBW32(r, g, b, 0);
    SEGMENT.setPixelColor(i, color);
    if (i == SEGLEN -1U && SEGENV.aux1 != (it & 0xFFFFU)) { //new first color in next frame
      SEGENV.step = color;
      SEGENV.aux0 = prng.getSeed();
    }
  }

  SEGENV.aux1 = it & 0xFFFF;

  prng.setSeed(prevSeed); // restore original seed so other effects can use "random" PRNG
}
static const char _data_FX_MODE_RANDOM_CHASE[] PROGMEM = "Stream 2@!;;";


//7 bytes
typedef struct Oscillator {
  uint16_t pos;
  uint8_t  size;
  int8_t   dir;
  uint8_t  speed;
} oscillator;

/*
/  Oscillating bars of color, updated with standard framerate
*/
void mode_oscillate(void) {
  constexpr unsigned numOscillators = 3;
  constexpr unsigned dataSize = sizeof(oscillator) * numOscillators;

  if (!SEGENV.allocateData(dataSize)) FX_FALLBACK_STATIC; //allocation failed

  Oscillator* oscillators = reinterpret_cast<Oscillator*>(SEGENV.data);

  if (SEGENV.call == 0)
  {
    oscillators[0] = {(uint16_t)(SEGLEN/4),   (uint8_t)(SEGLEN/8),  1, 1};
    oscillators[1] = {(uint16_t)(SEGLEN/4*3), (uint8_t)(SEGLEN/8),  1, 2};
    oscillators[2] = {(uint16_t)(SEGLEN/4*2), (uint8_t)(SEGLEN/8), -1, 1};
  }

  uint32_t cycleTime = 20 + (2 * (uint32_t)(255 - SEGMENT.speed));
  uint32_t it = strip.now / cycleTime;

  for (unsigned i = 0; i < numOscillators; i++) {
    // if the counter has increased, move the oscillator by the random step
    if (it != SEGENV.step) oscillators[i].pos += oscillators[i].dir * oscillators[i].speed;
    oscillators[i].size = SEGLEN/(3+SEGMENT.intensity/8);
    if((oscillators[i].dir == -1) && (oscillators[i].pos > SEGLEN << 1)) { // use integer overflow
      oscillators[i].pos = 0;
      oscillators[i].dir = 1;
      // make bigger steps for faster speeds
      oscillators[i].speed = SEGMENT.speed > 100 ? hw_random8(2, 4):hw_random8(1, 3);
    }
    if((oscillators[i].dir == 1) && (oscillators[i].pos >= (SEGLEN - 1))) {
      oscillators[i].pos = SEGLEN - 1;
      oscillators[i].dir = -1;
      oscillators[i].speed = SEGMENT.speed > 100 ? hw_random8(2, 4):hw_random8(1, 3);
    }
  }

  for (unsigned i = 0; i < SEGLEN; i++) {
    uint32_t color = BLACK;
    for (unsigned j = 0; j < numOscillators; j++) {
      if((int)i >= (int)oscillators[j].pos - oscillators[j].size && i <= oscillators[j].pos + oscillators[j].size) {
        color = (color == BLACK) ? SEGCOLOR(j) : color_blend(color, SEGCOLOR(j), uint8_t(128));
      }
    }
    SEGMENT.setPixelColor(i, color);
  }

  SEGENV.step = it;
}
static const char _data_FX_MODE_OSCILLATE[] PROGMEM = "Oscillate";


void mode_lightning(void) {
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;
  unsigned ledstart = hw_random16(SEGLEN);               // Determine starting location of flash
  unsigned ledlen = 1 + hw_random16(SEGLEN -ledstart);   // Determine length of flash (not to go beyond NUM_LEDS-1)
  uint8_t bri = 255/hw_random8(1, 3);

  if (SEGENV.aux1 == 0) //init, leader flash
  {
    SEGENV.aux1 = hw_random8(4, 4 + SEGMENT.intensity/20); //number of flashes
    SEGENV.aux1 *= 2;

    bri = 52; //leader has lower brightness
    SEGENV.aux0 = 200; //200ms delay after leader
  }

  if (!SEGMENT.check2) SEGMENT.fill(SEGCOLOR(1));

  if (SEGENV.aux1 > 3 && !(SEGENV.aux1 & 0x01)) { //flash on even number >2
    for (unsigned i = ledstart; i < ledstart + ledlen; i++)
    {
      SEGMENT.setPixelColor(i,SEGMENT.color_from_palette(i, true, PALETTE_SOLID_WRAP, 0, bri));
    }
    SEGENV.aux1--;

    SEGENV.step = strip.now;
    //return hw_random8(4, 10); // each flash only lasts one frame/every 24ms... originally 4-10 milliseconds
  } else {
    if (strip.now - SEGENV.step > SEGENV.aux0) {
      SEGENV.aux1--;
      if (SEGENV.aux1 < 2) SEGENV.aux1 = 0;

      SEGENV.aux0 = (50 + hw_random8(100)); //delay between flashes
      if (SEGENV.aux1 == 2) {
        SEGENV.aux0 = (hw_random8(255 - SEGMENT.speed) * 100); // delay between strikes
      }
      SEGENV.step = strip.now;
    }
  }
}
static const char _data_FX_MODE_LIGHTNING[] PROGMEM = "Lightning@!,!,,,,,Overlay;!,!;!";

// combined function from original pride and colorwaves
void mode_colorwaves_pride_base(bool isPride2015) {
  unsigned duration = 10 + SEGMENT.speed;
  unsigned sPseudotime = SEGENV.step;
  unsigned sHue16 = SEGENV.aux0;

  uint8_t sat8 = isPride2015 ? beatsin88_t(87, 220, 250) : 255;
  unsigned brightdepth = beatsin88_t(341, 96, 224);
  unsigned brightnessthetainc16 = beatsin88_t(203, (25 * 256), (40 * 256));
  unsigned msmultiplier = beatsin88_t(147, 23, 60);

  unsigned hue16 = sHue16;
  unsigned hueinc16 = isPride2015 ? beatsin88_t(113, 1, 3000) : 
                                     beatsin88_t(113, 60, 300) * SEGMENT.intensity * 10 / 255;

  sPseudotime += duration * msmultiplier;
  sHue16 += duration * beatsin88_t(400, 5, 9);
  unsigned brightnesstheta16 = sPseudotime;

  for (unsigned i = 0; i < SEGLEN; i++) {
    hue16 += hueinc16;
    uint8_t hue8;

    if (isPride2015) {
      hue8 = hue16 >> 8;
    } else {
      unsigned h16_128 = hue16 >> 7;
      hue8 = (h16_128 & 0x100) ? (255 - (h16_128 >> 1)) : (h16_128 >> 1);
    }

    brightnesstheta16 += brightnessthetainc16;
    unsigned b16 = sin16_t(brightnesstheta16) + 32768;
    unsigned bri16 = (uint32_t)((uint32_t)b16 * (uint32_t)b16) / 65536;
    uint8_t bri8 = (uint32_t)(((uint32_t)bri16) * brightdepth) / 65536;
    bri8 += (255 - brightdepth);

    if (isPride2015) {
      CRGBW newcolor = CRGB(CHSV(hue8, sat8, bri8));
      newcolor.color32 = gamma32inv(newcolor.color32);
      SEGMENT.blendPixelColor(i, newcolor, 64);
    } else {
      SEGMENT.blendPixelColor(i, SEGMENT.color_from_palette(hue8, false, PALETTE_SOLID_WRAP, 0, bri8), 128);
    }
  }

  SEGENV.step = sPseudotime;
  SEGENV.aux0 = sHue16;
}

// Pride2015
// Animated, ever-changing rainbows.
// by Mark Kriegsman: https://gist.github.com/kriegsman/964de772d64c502760e5
void mode_pride_2015(void) {
  mode_colorwaves_pride_base(true);
}
static const char _data_FX_MODE_PRIDE_2015[] PROGMEM = "Pride 2015@!;;";

// ColorWavesWithPalettes by Mark Kriegsman: https://gist.github.com/kriegsman/8281905786e8b2632aeb
// This function draws color waves with an ever-changing,
// widely-varying set of parameters, using a color palette.
void mode_colorwaves() {
  mode_colorwaves_pride_base(false);
}
static const char _data_FX_MODE_COLORWAVES[] PROGMEM = "Colorwaves@!,Hue;!;!;;pal=26";


//eight colored dots, weaving in and out of sync with each other
void mode_juggle(void) {
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;

  SEGMENT.fadeToBlackBy(192 - (3*SEGMENT.intensity/4));
  CRGB fastled_col;
  byte dothue = 0;
  for (int i = 0; i < 8; i++) {
    int index = 0 + beatsin88_t((16 + SEGMENT.speed)*(i + 7), 0, SEGLEN -1);
    fastled_col = CRGB(SEGMENT.getPixelColor(index));
    fastled_col |= (SEGMENT.palette==0)?CHSV(dothue, 220, 255):CRGB(ColorFromPalette(SEGPALETTE, dothue, 255));
    SEGMENT.setPixelColor(index, fastled_col);
    dothue += 32;
  }
}
static const char _data_FX_MODE_JUGGLE[] PROGMEM = "Juggle@!,Trail;;!;;sx=64,ix=128";


void mode_palette() {
  // Set up some compile time constants so that we can handle integer and float based modes using the same code base.
#ifdef ESP8266
  using mathType = int32_t;
  using wideMathType = int64_t;
  using angleType = unsigned;
  constexpr mathType sInt16Scale             = 0x7FFF;
  constexpr mathType maxAngle                = 0x8000;
  constexpr mathType staticRotationScale     = 256;
  constexpr mathType animatedRotationScale   = 1;
  constexpr int16_t (*sinFunction)(uint16_t) = &sin16_t;
  constexpr int16_t (*cosFunction)(uint16_t) = &cos16_t;
#else
  using mathType = float;
  using wideMathType = float;
  using angleType = float;
  constexpr mathType sInt16Scale           = 1.0f;
  constexpr mathType maxAngle              = M_PI / 256.0;
  constexpr mathType staticRotationScale   = 1.0f;
  constexpr mathType animatedRotationScale = M_TWOPI / double(0xFFFF);
  constexpr float (*sinFunction)(float)    = &sin_t;
  constexpr float (*cosFunction)(float)    = &cos_t;
#endif
  const bool isMatrix = strip.isMatrix;
  const int cols = SEG_W;
  const int rows = isMatrix ? SEG_H : strip.getActiveSegmentsNum();

  const int  inputShift           = SEGMENT.speed;
  const int  inputSize            = SEGMENT.intensity;
  const int  inputRotation        = SEGMENT.custom1;
  const bool inputAnimateShift    = SEGMENT.check1;
  const bool inputAnimateRotation = SEGMENT.check2;
  const bool inputAssumeSquare    = SEGMENT.check3;

  const angleType theta = (!inputAnimateRotation) ? ((inputRotation + 128) * maxAngle / staticRotationScale) : (((strip.now * ((inputRotation >> 4) +1)) & 0xFFFF) * animatedRotationScale);
  const mathType sinTheta = sinFunction(theta);
  const mathType cosTheta = cosFunction(theta);

  const mathType maxX    = std::max(1, cols-1);
  const mathType maxY    = std::max(1, rows-1);
  // Set up some parameters according to inputAssumeSquare, so that we can handle anamorphic mode using the same code base.
  const mathType maxXIn  =  inputAssumeSquare ? maxX : mathType(1);
  const mathType maxYIn  =  inputAssumeSquare ? maxY : mathType(1);
  const mathType maxXOut = !inputAssumeSquare ? maxX : mathType(1);
  const mathType maxYOut = !inputAssumeSquare ? maxY : mathType(1);
  const mathType centerX = sInt16Scale * maxXOut / mathType(2);
  const mathType centerY = sInt16Scale * maxYOut / mathType(2);
  // The basic idea for this effect is to rotate a rectangle that is filled with the palette along one axis, then map our
  // display to it, to find what color a pixel should have.
  // However, we want a) no areas of solid color (in front of or behind the palette), and b) we want to make use of the full palette.
  // So the rectangle needs to have exactly the right size. That size depends on the rotation.
  // This scale computation here only considers one dimension. You can think of it like the rectangle is always scaled so that
  // the left and right most points always match the left and right side of the display.
  const mathType scale = std::abs(sinTheta) + (std::abs(cosTheta) * maxYOut / maxXOut);
  // 2D simulation:
  // If we are dealing with a 1D setup, we assume that each segment represents one line on a 2-dimensional display.
  // The function is called once per segments, so we need to handle one line at a time.
  const int yFrom = isMatrix ? 0 : strip.getCurrSegmentId();
  const int yTo   = isMatrix ? maxY : yFrom;
  for (int y = yFrom; y <= yTo; ++y) {
    // translate, scale, rotate
    const mathType ytCosTheta = mathType((wideMathType(cosTheta) * wideMathType(y * sInt16Scale - centerY * maxYIn))/wideMathType(maxYIn * scale));
    for (int x = 0; x < cols; ++x) {
      // translate, scale, rotate
      const mathType xtSinTheta = mathType((wideMathType(sinTheta) * wideMathType(x * sInt16Scale - centerX * maxXIn))/wideMathType(maxXIn * scale));
      // Map the pixel coordinate to an imaginary-rectangle-coordinate.
      // The y coordinate doesn't actually matter, as our imaginary rectangle is filled with the palette from left to right,
      // so all points at a given x-coordinate have the same color.
      const mathType sourceX = xtSinTheta + ytCosTheta + centerX;
      // The computation was scaled just right so that the result should always be in range [0, maxXOut], but enforce this anyway
      // to account for imprecision. Then scale it so that the range is [0, 255], which we can use with the palette.
      int colorIndex = (std::min(std::max(sourceX, mathType(0)), maxXOut * sInt16Scale) * wideMathType(255)) / (sInt16Scale * maxXOut);
      // inputSize determines by how much we want to scale the palette:
      // values < 128 display a fraction of a palette,
      // values > 128 display multiple palettes.
      if (inputSize <= 128) {
        colorIndex = (colorIndex * inputSize) / 128;
      } else {
        // Linear function that maps colorIndex 128=>1, 256=>9.
        // With this function every full palette repetition is exactly 16 configuration steps wide.
        // That allows displaying exactly 2 repetitions for example.
        colorIndex = ((inputSize - 112) * colorIndex) / 16;
      }
      // Finally, shift the palette a bit.
      const int paletteOffset = (!inputAnimateShift) ? (inputShift) : (((strip.now * ((inputShift >> 3) +1)) & 0xFFFF) >> 8);
      colorIndex -= paletteOffset;
      const uint32_t color = SEGMENT.color_wheel((uint8_t)colorIndex);
      if (isMatrix) {
        SEGMENT.setPixelColorXY(x, y, color);
      } else {
        SEGMENT.setPixelColor(x, color);
      }
    }
  }
}
static const char _data_FX_MODE_PALETTE[] PROGMEM = "Palette@Shift,Size,Rotation,,,Animate Shift,Animate Rotation,Anamorphic;;!;12;ix=112,c1=0,o1=1,o2=0,o3=1";

#if defined(WLED_PS_DONT_REPLACE_1D_FX) || defined(WLED_PS_DONT_REPLACE_2D_FX)
// WLED limitation: Analog Clock overlay will NOT work when Fire2012 is active
// Fire2012 by Mark Kriegsman, July 2012
// as part of "Five Elements" shown here: http://youtu.be/knWiGsmgycY
////
// This basic one-dimensional 'fire' simulation works roughly as follows:
// There's a underlying array of 'heat' cells, that model the temperature
// at each point along the line.  Every cycle through the simulation,
// four steps are performed:
//  1) All cells cool down a little bit, losing heat to the air
//  2) The heat from each cell drifts 'up' and diffuses a little
//  3) Sometimes randomly new 'sparks' of heat are added at the bottom
//  4) The heat from each cell is rendered as a color into the leds array
//     The heat-to-color mapping uses a black-body radiation approximation.
//
// Temperature is in arbitrary units from 0 (cold black) to 255 (white hot).
//
// This simulation scales it self a bit depending on SEGLEN; it should look
// "OK" on anywhere from 20 to 100 LEDs without too much tweaking.
//
// I recommend running this simulation at anywhere from 30-100 frames per second,
// meaning an interframe delay of about 10-35 milliseconds.
//
// Looks best on a high-density LED setup (60+ pixels/meter).
//
//
// There are two main parameters you can play with to control the look and
// feel of your fire: COOLING (used in step 1 above) (Speed = COOLING), and SPARKING (used
// in step 3 above) (Effect Intensity = Sparking).
void mode_fire_2012() {
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;
  const unsigned strips = SEGMENT.nrOfVStrips();
  if (!SEGENV.allocateData(strips * SEGLEN)) FX_FALLBACK_STATIC; //allocation failed
  byte* heat = SEGENV.data;

  const uint32_t it = strip.now >> 5; //div 32

  struct virtualStrip {
    static void runStrip(uint16_t stripNr, byte* heat, uint32_t it) {

      const uint8_t ignition = MAX(3,SEGLEN/10);  // ignition area: 10% of segment length or minimum 3 pixels

      // Step 1.  Cool down every cell a little
      for (unsigned i = 0; i < SEGLEN; i++) {
        uint8_t cool = (it != SEGENV.step) ? hw_random8((((20 + SEGMENT.speed/3) * 16) / SEGLEN)+2) : hw_random8(4);
        uint8_t minTemp = (i<ignition) ? (ignition-i)/4 + 16 : 0;  // should not become black in ignition area
        uint8_t temp = qsub8(heat[i], cool);
        heat[i] = temp<minTemp ? minTemp : temp;
      }

      if (it != SEGENV.step) {
        // Step 2.  Heat from each cell drifts 'up' and diffuses a little
        for (int k = SEGLEN -1; k > 1; k--) {
          heat[k] = (heat[k - 1] + (heat[k - 2]<<1) ) / 3;  // heat[k-2] multiplied by 2
        }

        // Step 3.  Randomly ignite new 'sparks' of heat near the bottom
        if (hw_random8() <= SEGMENT.intensity) {
          uint8_t y = hw_random8(ignition);
          uint8_t boost = (17+SEGMENT.custom3) * (ignition - y/2) / ignition; // integer math!
          heat[y] = qadd8(heat[y], hw_random8(96+2*boost,207+boost));
        }
      }

      // Step 4.  Map from heat cells to LED colors
      for (unsigned j = 0; j < SEGLEN; j++) {
        SEGMENT.setPixelColor(indexToVStrip(j, stripNr), ColorFromPalette(SEGPALETTE, min(heat[j], byte(240)), 255, NOBLEND));
      }
    }
  };

  for (unsigned stripNr=0; stripNr<strips; stripNr++)
    virtualStrip::runStrip(stripNr, &heat[stripNr * SEGLEN], it);

  if (SEGMENT.is2D()) {
    uint8_t blurAmount = SEGMENT.custom2 >> 2;
    if (blurAmount > 48) blurAmount += blurAmount-48;             // extra blur when slider > 192  (bush burn)
    if (blurAmount < 16) SEGMENT.blurCols(SEGMENT.custom2 >> 1);  // no side-burn when slider < 64 (faster)
    else SEGMENT.blur(blurAmount);
  }

  if (it != SEGENV.step)
    SEGENV.step = it;
}
static const char _data_FX_MODE_FIRE_2012[] PROGMEM = "Fire 2012@Cooling,Spark rate,,2D Blur,Boost;;!;1;pal=35,sx=64,ix=160,m12=1,c2=128"; // bars
#endif // WLED_PS_DONT_REPLACE_x_FX

// colored stripes pulsing at a defined Beats-Per-Minute (BPM)
void mode_bpm() {
  uint32_t stp = (strip.now / 20) & 0xFF;
  uint8_t beat = beatsin8_t(SEGMENT.speed, 64, 255);
  for (unsigned i = 0; i < SEGLEN; i++) {
    SEGMENT.setPixelColor(i, SEGMENT.color_from_palette(stp + (i * 2), false, PALETTE_SOLID_WRAP, 0, beat - stp + (i * 10)));
  }
}
static const char _data_FX_MODE_BPM[] PROGMEM = "Bpm@!;!;!;;sx=64";


void mode_fillnoise8() {
  if (SEGENV.call == 0) SEGENV.step = hw_random();
  for (unsigned i = 0; i < SEGLEN; i++) {
    unsigned index = perlin8(i * SEGLEN, SEGENV.step + i * SEGLEN);
    SEGMENT.setPixelColor(i, SEGMENT.color_from_palette(index, false, PALETTE_SOLID_WRAP, 0));
  }
  SEGENV.step += beatsin8_t(SEGMENT.speed, 1, 6); //10,1,4
}
static const char _data_FX_MODE_FILLNOISE8[] PROGMEM = "Fill Noise@!;!;!";


void mode_noise16_1() {
  unsigned scale = 320;                                       // the "zoom factor" for the noise
  SEGENV.step += (1 + SEGMENT.speed/16);

  for (unsigned i = 0; i < SEGLEN; i++) {
    unsigned shift_x = beatsin8_t(11);                          // the x position of the noise field swings @ 17 bpm
    unsigned shift_y = SEGENV.step/42;                        // the y position becomes slowly incremented
    unsigned real_x = (i + shift_x) * scale;                  // the x position of the noise field swings @ 17 bpm
    unsigned real_y = (i + shift_y) * scale;                  // the y position becomes slowly incremented
    uint32_t real_z = SEGENV.step;                            // the z position becomes quickly incremented
    unsigned noise = perlin16(real_x, real_y, real_z) >> 8;   // get the noise data and scale it down
    unsigned index = sin8_t(noise * 3);                         // map LED color based on noise data

    SEGMENT.setPixelColor(i, SEGMENT.color_from_palette(index, false, PALETTE_SOLID_WRAP, 0));
  }
}
static const char _data_FX_MODE_NOISE16_1[] PROGMEM = "Noise 1@!;!;!;;pal=20";


void mode_noise16_2() {
  unsigned scale = 1000;                                        // the "zoom factor" for the noise
  SEGENV.step += (1 + (SEGMENT.speed >> 1));

  for (unsigned i = 0; i < SEGLEN; i++) {
    unsigned shift_x = SEGENV.step >> 6;                        // x as a function of time
    uint32_t real_x = (i + shift_x) * scale;                    // calculate the coordinates within the noise field
    unsigned noise = perlin16(real_x, 0, 4223) >> 8;            // get the noise data and scale it down
    unsigned index = sin8_t(noise * 3);                           // map led color based on noise data

    SEGMENT.setPixelColor(i, SEGMENT.color_from_palette(index, false, PALETTE_SOLID_WRAP, 0, noise));
  }
}
static const char _data_FX_MODE_NOISE16_2[] PROGMEM = "Noise 2@!;!;!;;pal=43";


void mode_noise16_3() {
  unsigned scale = 800;                                       // the "zoom factor" for the noise
  SEGENV.step += (1 + SEGMENT.speed);

  for (unsigned i = 0; i < SEGLEN; i++) {
    unsigned shift_x = 4223;                                  // no movement along x and y
    unsigned shift_y = 1234;
    uint32_t real_x = (i + shift_x) * scale;                  // calculate the coordinates within the noise field
    uint32_t real_y = (i + shift_y) * scale;                  // based on the precalculated positions
    uint32_t real_z = SEGENV.step*8;
    unsigned noise = perlin16(real_x, real_y, real_z) >> 8;   // get the noise data and scale it down
    unsigned index = sin8_t(noise * 3);                         // map led color based on noise data

    SEGMENT.setPixelColor(i, SEGMENT.color_from_palette(index, false, PALETTE_SOLID_WRAP, 0, noise));
  }
}
static const char _data_FX_MODE_NOISE16_3[] PROGMEM = "Noise 3@!;!;!;;pal=35";


//https://github.com/aykevl/ledstrip-spark/blob/master/ledstrip.ino
void mode_noise16_4() {
  uint32_t stp = (strip.now * SEGMENT.speed) >> 7;
  for (unsigned i = 0; i < SEGLEN; i++) {
    int index = perlin16(uint32_t(i) << 12, stp);
    SEGMENT.setPixelColor(i, SEGMENT.color_from_palette(index, false, PALETTE_SOLID_WRAP, 0));
  }
}
static const char _data_FX_MODE_NOISE16_4[] PROGMEM = "Noise 4@!;!;!;;pal=26";


//based on https://gist.github.com/kriegsman/5408ecd397744ba0393e
void mode_colortwinkle() {
  unsigned dataSize = (SEGLEN+7) >> 3; //1 bit per LED
  if (!SEGENV.allocateData(dataSize)) FX_FALLBACK_STATIC; //allocation failed

  //limit update rate
  if (strip.now - SEGENV.step < FRAMETIME_FIXED) return;
  SEGENV.step = strip.now;

  CRGBW col, prev;
  uint8_t fadeUpAmount = strip.getBrightness()>28 ? 8 + (SEGMENT.speed>>2) : 68-strip.getBrightness();
  uint8_t fadeDownAmount = strip.getBrightness()>28 ? 8 + (SEGMENT.speed>>3) : 68-strip.getBrightness();
  for (unsigned i = 0; i < SEGLEN; i++) {
    CRGBW cur = SEGMENT.getPixelColor(i);
    prev = cur;
    unsigned index = i >> 3;
    unsigned  bitNum = i & 0x07;
    bool fadeUp = bitRead(SEGENV.data[index], bitNum);

    if (fadeUp) {
      CRGBW incrementalColor = color_fade(cur, fadeUpAmount, true);
      col = color_add(cur, incrementalColor);

      if (col.r == 255 || col.g == 255 || col.b == 255) {
        bitWrite(SEGENV.data[index], bitNum, false);
      }

      if (col == cur) {  // color_add did nothing, fix "stuck" pixels by adding the color to itself
        col = color_add(col, col);
      }
      SEGMENT.setPixelColor(i, col);
    }
    else {
      col = color_fade(cur, 255 - fadeDownAmount, false);
      SEGMENT.setPixelColor(i, col);
    }
  }

  for (unsigned j = 0; j <= SEGLEN / 50; j++) {
    if (hw_random8() <= SEGMENT.intensity) {
      for (unsigned times = 0; times < 5; times++) { //attempt to spawn a new pixel 5 times
        int i = hw_random16(SEGLEN);
        if (SEGMENT.getPixelColor(i) == 0) {
          unsigned index = i >> 3;
          unsigned  bitNum = i & 0x07;
          bitWrite(SEGENV.data[index], bitNum, true);
          SEGMENT.setPixelColor(i, ColorFromPalette(SEGPALETTE, hw_random8(), gamma8inv(64), NOBLEND));  // note on gamma8inv: inverting results in non-linear brightness fade as originally designed
          break; //only spawn 1 new pixel per frame per 50 LEDs
        }
      }
    }
  }
}
static const char _data_FX_MODE_COLORTWINKLE[] PROGMEM = "Colortwinkles@Fade speed,Spawn speed;;!;;m12=0"; //pixels


//Calm effect, like a lake at night
void mode_lake() {
  unsigned sp = SEGMENT.speed/10;
  int wave1 = beatsin8_t(sp +2, -64,64);
  int wave2 = beatsin8_t(sp +1, -64,64);
  int wave3 = beatsin8_t(sp +2,   0,80);

  for (unsigned i = 0; i < SEGLEN; i++)
  {
    int index = cos8_t((i*15)+ wave1)/2 + cubicwave8((i*23)+ wave2)/2;
    uint8_t lum = (index > wave3) ? index - wave3 : 0;
    SEGMENT.setPixelColor(i, SEGMENT.color_from_palette(index, false, false, 0, lum));
  }
}
static const char _data_FX_MODE_LAKE[] PROGMEM = "Lake@!;Fx;!";


// meteor effect & meteor smooth (merged by @dedehai)
// send a meteor from begining to to the end of the strip with a trail that randomly decays.
// adapted from https://www.tweaking4all.com/hardware/arduino/adruino-led-strip-effects/#LEDStripEffectMeteorRain
void mode_meteor() {
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;
  if (!SEGENV.allocateData(SEGLEN)) FX_FALLBACK_STATIC; //allocation failed
  const bool meteorSmooth = SEGMENT.check3;
  byte* trail = SEGENV.data;

  const unsigned meteorSize = 1 + SEGLEN / 20; // 5%
  uint16_t meteorstart;
  if(meteorSmooth) meteorstart = map((SEGENV.step >> 6 & 0xFF), 0, 255, 0, SEGLEN -1);
  else {
    unsigned counter = strip.now * ((SEGMENT.speed >> 2) + 8);
    meteorstart = (counter * SEGLEN) >> 16;
  }

  const int max = SEGMENT.palette==5 || !SEGMENT.check1 ? 240 : 255;
  // fade all leds to colors[1] in LEDs one step
  for (unsigned i = 0; i < SEGLEN; i++) {
    uint32_t col;
    if (hw_random8() <= 255 - SEGMENT.intensity) {
      if(meteorSmooth) {
        if (trail[i] > 0) {
          int change = trail[i] + 4 - hw_random8(24); //change each time between -20 and +4
          trail[i] = constrain(change, 0, max);
        }
        col = SEGMENT.check1 ? SEGMENT.color_from_palette(i, true, false, 0, trail[i]) : SEGMENT.color_from_palette(trail[i], false, true, 255);
      }
      else {
        trail[i] = scale8(trail[i], 128 + hw_random8(127));
        int index = trail[i];
        int idx = 255;
        int bri = SEGMENT.palette==35 || SEGMENT.palette==36 ? 255 : trail[i];
        if (!SEGMENT.check1) {
          idx = 0;
          index = map(i,0,SEGLEN,0,max);
          bri = trail[i];
        }
        col = SEGMENT.color_from_palette(index, false, false, idx, bri);  // full brightness for Fire
      }
      SEGMENT.setPixelColor(i, col);
    }
  }

  // draw meteor
  for (unsigned j = 0; j < meteorSize; j++) {
    unsigned index = (meteorstart + j) % SEGLEN;
    if(meteorSmooth) {
        trail[index] = max;
        uint32_t col = SEGMENT.check1 ? SEGMENT.color_from_palette(index, true, false, 0, trail[index]) : SEGMENT.color_from_palette(trail[index], false, true, 255);
        SEGMENT.setPixelColor(index, col);
    }
    else{
      int idx = 255;
      int i = trail[index] = max;
      if (!SEGMENT.check1) {
        i = map(index,0,SEGLEN,0,max);
        idx = 0;
      }
      uint32_t col = SEGMENT.color_from_palette(i, false, false, idx, 255); // full brightness
      SEGMENT.setPixelColor(index, col);
    }
  }

  SEGENV.step += SEGMENT.speed +1;
}
static const char _data_FX_MODE_METEOR[] PROGMEM = "Meteor@!,Trail,,,,Gradient,,Smooth;;!;1";


//Railway Crossing / Christmas Fairy lights
void mode_railway() {
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;
  unsigned dur = (256 - SEGMENT.speed) * 40;
  uint16_t rampdur = (dur * SEGMENT.intensity) >> 8;
  if (SEGENV.step > dur)
  {
    //reverse direction
    SEGENV.step = 0;
    SEGENV.aux0 = !SEGENV.aux0;
  }
  unsigned pos = 255;
  if (rampdur != 0)
  {
    unsigned p0 = (SEGENV.step * 255) / rampdur;
    if (p0 < 255) pos = p0;
  }
  if (SEGENV.aux0) pos = 255 - pos;
  for (unsigned i = 0; i < SEGLEN; i += 2)
  {
    SEGMENT.setPixelColor(i, SEGMENT.color_from_palette(255 - pos, false, false, 255)); // do not use color 1 or 2, always use palette
    if (i < SEGLEN -1)
    {
      SEGMENT.setPixelColor(i + 1, SEGMENT.color_from_palette(pos, false, false, 255)); // do not use color 1 or 2, always use palette
    }
  }
  SEGENV.step += FRAMETIME;
}
static const char _data_FX_MODE_RAILWAY[] PROGMEM = "Railway@!,Smoothness;1,2;!;;pal=3";


//Water ripple
//propagation velocity from speed
//drop rate from intensity

//4 bytes
typedef struct Ripple {
  uint8_t state;
  uint8_t color;
  uint16_t pos;
} ripple;

#ifdef ESP8266
  #define MAX_RIPPLES   56
#else
  #define MAX_RIPPLES  100
#endif
static void ripple_base(uint8_t blurAmount = 0) {
  unsigned maxRipples = min(1 + (int)(SEGLEN >> 2), MAX_RIPPLES);  // 56 max for 16 segment ESP8266
  unsigned dataSize = sizeof(ripple) * maxRipples;

  if (!SEGENV.allocateData(dataSize)) FX_FALLBACK_STATIC; //allocation failed

  Ripple* ripples = reinterpret_cast<Ripple*>(SEGENV.data);

  //draw wave
  for (unsigned i = 0; i < maxRipples; i++) {
    unsigned ripplestate = ripples[i].state;
    if (ripplestate) {
      unsigned rippledecay = (SEGMENT.speed >> 4) +1; //faster decay if faster propagation
      unsigned rippleorigin = ripples[i].pos;
      uint32_t col = SEGMENT.color_from_palette(ripples[i].color, false, false, 255);
      unsigned propagation = ((ripplestate/rippledecay - 1) * (SEGMENT.speed + 1));
      int propI = propagation >> 8;
      unsigned propF = propagation & 0xFF;
      unsigned amp = (ripplestate < 17) ? triwave8((ripplestate-1)*8) : map(ripplestate,17,255,255,2);

      #ifndef WLED_DISABLE_2D
      if (SEGMENT.is2D()) {
        propI /= 2;
        unsigned cx = rippleorigin >> 8;
        unsigned cy = rippleorigin & 0xFF;
        unsigned mag = scale8(sin8_t((propF>>2)), amp);
        if (propI > 0) SEGMENT.drawCircle(cx, cy, propI, color_blend(SEGMENT.getPixelColorXY(cx + propI, cy), col, mag), true);
      } else
      #endif
      {
        int left = rippleorigin - propI -1;
        int right = rippleorigin + propI +2;
        for (int v = 0; v < 4; v++) {
          uint8_t mag = scale8(cubicwave8((propF>>2) + v * 64), amp);
          SEGMENT.setPixelColor(left + v, color_blend(SEGMENT.getPixelColor(left + v), col, mag)); // TODO
          SEGMENT.setPixelColor(right - v, color_blend(SEGMENT.getPixelColor(right - v), col, mag)); // TODO
        }
      }
      ripplestate += rippledecay;
      ripples[i].state = (ripplestate > 254) ? 0 : ripplestate;
    } else {//randomly create new wave
      if (hw_random16(IBN + 10000) <= (SEGMENT.intensity >> (SEGMENT.is2D()*3))) {
        ripples[i].state = 1;
        ripples[i].pos = SEGMENT.is2D() ? ((hw_random8(SEG_W)<<8) | (hw_random8(SEG_H))) : hw_random16(SEGLEN);
        ripples[i].color = hw_random8(); //color
      }
    }
  }
  SEGMENT.blur(blurAmount);
}
#undef MAX_RIPPLES


void mode_ripple(void) {
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;
  if(SEGMENT.custom1 || SEGMENT.check2) // blur or overlay
    SEGMENT.fade_out(250);
  else
    SEGMENT.fill(SEGCOLOR(1));

  ripple_base(SEGMENT.custom1>>1);
}
static const char _data_FX_MODE_RIPPLE[] PROGMEM = "Ripple@!,Wave #,Blur,,,,Overlay;,!;!;12;c1=0";


void mode_ripple_rainbow(void) {
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;
  if (SEGENV.call ==0) {
    SEGENV.aux0 = hw_random8();
    SEGENV.aux1 = hw_random8();
  }
  if (SEGENV.aux0 == SEGENV.aux1) {
    SEGENV.aux1 = hw_random8();
  } else if (SEGENV.aux1 > SEGENV.aux0) {
    SEGENV.aux0++;
  } else {
    SEGENV.aux0--;
  }
  SEGMENT.fill(color_blend(SEGMENT.color_wheel(SEGENV.aux0),BLACK,uint8_t(235)));
  ripple_base();
}
static const char _data_FX_MODE_RIPPLE_RAINBOW[] PROGMEM = "Ripple Rainbow@!,Wave #;;!;12";


//  TwinkleFOX by Mark Kriegsman: https://gist.github.com/kriegsman/756ea6dcae8e30845b5a
//
//  TwinkleFOX: Twinkling 'holiday' lights that fade in and out.
//  Colors are chosen from a palette. Read more about this effect using the link above!
static CRGBW twinklefox_one_twinkle(uint32_t ms, uint8_t salt, bool cat)
{
  // Overall twinkle speed (changed)
  unsigned ticks = ms / SEGENV.aux0;
  unsigned fastcycle8 = uint8_t(ticks);
  uint16_t slowcycle16 = (ticks >> 8) + salt;
  slowcycle16 += sin8_t(slowcycle16);
  slowcycle16 = (slowcycle16 * 2053) + 1384;
  uint8_t slowcycle8 = (slowcycle16 & 0xFF) + (slowcycle16 >> 8);

  // Overall twinkle density.
  // 0 (NONE lit) to 8 (ALL lit at once).
  // Default is 5.
  unsigned twinkleDensity = (SEGMENT.intensity >> 5) +1;

  unsigned bright = 0;
  if (((slowcycle8 & 0x0E)/2) < twinkleDensity) {
    unsigned ph = fastcycle8;
    // This is like 'triwave8', which produces a
    // symmetrical up-and-down triangle sawtooth waveform, except that this
    // function produces a triangle wave with a faster attack and a slower decay
    if (cat) { //twinklecat, variant where the leds instantly turn on and fade off
      bright = 255 - ph;
      if (SEGMENT.check2) { //reverse checkbox, reverses the leds to fade on and instantly turn off
        bright = ph;
      }
    } else { //vanilla twinklefox
      if (ph < 86) {
      bright = ph * 3;
      } else {
        ph -= 86;
        bright = 255 - (ph + (ph/2));
      }
    }
  }

  unsigned hue = slowcycle8 - salt;
  CRGBW c;
  if (bright > 0) {
    c = ColorFromPalette(SEGPALETTE, hue, gamma8inv(bright), NOBLEND); // note on gamma8inv: inverting results in non-linear brightness fade as originally designed
    if (!SEGMENT.check1) {
      // This code takes a pixel, and if its in the 'fading down'
      // part of the cycle, it adjusts the color a little bit like the
      // way that incandescent bulbs fade toward 'red' as they dim.
      if (fastcycle8 >= 128)
      {
        unsigned cooling = (fastcycle8 - 128) >> 4;
        c.g = qsub8(c.g, cooling);
        c.b = qsub8(c.b, cooling * 2);
      }
    }
  } else {
    c = 0; // black
  }
  return c;
}

//  This function loops over each pixel, calculates the
//  adjusted 'clock' that this pixel should use, and calls
//  "CalculateOneTwinkle" on each pixel.  It then displays
//  either the twinkle color of the background color,
//  whichever is brighter.
static void twinklefox_base(bool cat)
{
  // "PRNG16" is the pseudorandom number generator
  // It MUST be reset to the same starting value each time
  // this function is called, so that the sequence of 'random'
  // numbers that it generates is (paradoxically) stable.
  uint16_t PRNG16 = 11337;

  // Calculate speed
  if (SEGMENT.speed > 100) SEGENV.aux0 = 3 + ((255 - SEGMENT.speed) >> 3);
  else SEGENV.aux0 = 22 + ((100 - SEGMENT.speed) >> 1);

  // Set up the background color, "bg". Note: using gamma invert for brightness as the FX was written without any gamma correction, it will dim down too much now
  CRGBW bg = SEGCOLOR(1);
  unsigned bglight = bg.getRGBaverage();
  if (bglight > 64) {
    bg = color_fade(bg, gamma8inv(16), true); // very bright, so scale to 1/16th
  } else if (bglight > 16) {
    bg = color_fade(bg, gamma8inv(64), true); // not that bright, so scale to 1/4
  } else {
    bg = color_fade(bg, gamma8inv(86), true); // dim, scale to 1/3rd
  }

  bglight = bg.getRGBaverage(); // update after scaling

  for (unsigned i = 0; i < SEGLEN; i++) {

    PRNG16 = (uint16_t)(PRNG16 * 2053) + 1384; // next 'random' number
    unsigned myclockoffset16= PRNG16; // use that number as clock offset
    PRNG16 = (uint16_t)(PRNG16 * 2053) + 1384; // next 'random' number
    // use that number as clock speed adjustment factor (in 8ths, from 8/8ths to 23/8ths)
    unsigned myspeedmultiplierQ5_3 =  ((((PRNG16 & 0xFF)>>4) + (PRNG16 & 0x0F)) & 0x0F) + 0x08;
    uint32_t myclock30 = (uint32_t)((strip.now * myspeedmultiplierQ5_3) >> 3) + myclockoffset16;
    unsigned  myunique8 = PRNG16 >> 8; // get 'salt' value for this pixel

    // We now have the adjusted 'clock' for this pixel, now we call
    // the function that computes what color the pixel should be based
    // on the "brightness = f( time )" idea.
    CRGBW c = twinklefox_one_twinkle(myclock30, myunique8, cat);

    unsigned cbright = c.getRGBaverage();
    int deltabright = cbright - bglight;
    if (deltabright >= 32 || (bg==0)) {
      // If the new pixel is significantly brighter than the background color,
      // use the new color.
      SEGMENT.setPixelColor(i, c);
    } else if (deltabright > 0) {
      // If the new pixel is just slightly brighter than the background color,
      // mix a blend of the new color and the background color
      SEGMENT.setPixelColor(i, color_blend(bg, c, uint8_t(deltabright * 8)));
    } else {
      // if the new pixel is not at all brighter than the background color,
      // just use the background color.
      SEGMENT.setPixelColor(i, bg);
    }
  }
}

void mode_twinklefox()
{
  twinklefox_base(false);
}
static const char _data_FX_MODE_TWINKLEFOX[] PROGMEM = "Twinklefox@!,Twinkle rate,,,,Cool;!,!;!";


void mode_twinklecat()
{
  twinklefox_base(true);
}
static const char _data_FX_MODE_TWINKLECAT[] PROGMEM = "Twinklecat@!,Twinkle rate,,,,Cool,Reverse;!,!;!";


void mode_halloween_eyes()
{
  enum eyeState : uint8_t {
    initializeOn = 0,
    on,
    blink,
    initializeOff,
    off,

    count
  };
  struct EyeData {
    eyeState state;
    uint8_t color;
    uint16_t startPos;
    // duration + endTime could theoretically be replaced by a single endTime, however we would lose
    // the ability to end the animation early when the user reduces the animation time.
    uint16_t duration;
    uint32_t startTime;
    uint32_t blinkEndTime;
  };

  if (SEGLEN <= 1) FX_FALLBACK_STATIC;
  const unsigned maxWidth = strip.isMatrix ? SEG_W : SEGLEN;
  const unsigned HALLOWEEN_EYE_SPACE = MAX(2, strip.isMatrix ? SEG_W>>4: SEGLEN>>5);
  const unsigned HALLOWEEN_EYE_WIDTH = HALLOWEEN_EYE_SPACE/2;
  unsigned eyeLength = (2*HALLOWEEN_EYE_WIDTH) + HALLOWEEN_EYE_SPACE;
  if (eyeLength >= maxWidth) FX_FALLBACK_STATIC; //bail if segment too short

  if (!SEGENV.allocateData(sizeof(EyeData))) FX_FALLBACK_STATIC; //allocation failed
  EyeData& data = *reinterpret_cast<EyeData*>(SEGENV.data);

  if (!SEGMENT.check2) SEGMENT.fill(SEGCOLOR(1)); //fill background

  data.state = static_cast<eyeState>(data.state % eyeState::count);
  unsigned duration = max(uint16_t{1u}, data.duration);
  const uint32_t elapsedTime = strip.now - data.startTime;

  switch (data.state) {
    case eyeState::initializeOn: {
      // initialize the eyes-on state:
      // - select eye position and color
      // - select a duration
      // - immediately switch to eyes on state.

      data.startPos = hw_random16(0, maxWidth - eyeLength - 1);
      data.color = hw_random8();
      if (strip.isMatrix) SEGMENT.offset = hw_random16(SEG_H-1); // a hack: reuse offset since it is not used in matrices
      duration = 128u + hw_random16(SEGMENT.intensity*64u);
      data.duration = duration;
      data.state = eyeState::on;
      [[fallthrough]];
    }
    case eyeState::on: {
      // eyes-on steate:
      // - fade eyes in for some time
      // - keep eyes on until the pre-selected duration is over
      // - randomly switch to the blink (sub-)state, and initialize it with a blink duration (more precisely, a blink end time stamp)
      // - never switch to the blink state if the animation just started or is about to end

      unsigned start2ndEye = data.startPos + HALLOWEEN_EYE_WIDTH + HALLOWEEN_EYE_SPACE;
      // If the user reduces the input while in this state, limit the duration.
      duration = min(duration, (128u + (SEGMENT.intensity * 64u)));

      constexpr uint32_t minimumOnTimeBegin = 1024u;
      constexpr uint32_t minimumOnTimeEnd = 1024u;
      const uint32_t fadeInAnimationState = elapsedTime * uint32_t{256u * 8u} / duration;
      const uint32_t backgroundColor = SEGCOLOR(1);
      const uint32_t eyeColor = SEGMENT.color_from_palette(data.color, false, false, 0);
      uint32_t c = eyeColor;
      if (fadeInAnimationState < 256u) {
        c = color_blend(backgroundColor, eyeColor, uint8_t(fadeInAnimationState));
      } else if (elapsedTime > minimumOnTimeBegin) {
        const uint32_t remainingTime = (elapsedTime >= duration) ? 0u : (duration - elapsedTime);
        if (remainingTime > minimumOnTimeEnd) {
          if (hw_random8() < 4u)
          {
            c = backgroundColor;
            data.state = eyeState::blink;
            data.blinkEndTime = strip.now + hw_random8(8, 128);
          }
        }
      }

      if (c != backgroundColor) {
        // render eyes
        for (unsigned i = 0; i < HALLOWEEN_EYE_WIDTH; i++) {
          if (strip.isMatrix) {
            SEGMENT.setPixelColorXY(data.startPos + i, (unsigned)SEGMENT.offset, c);
            SEGMENT.setPixelColorXY(start2ndEye   + i, (unsigned)SEGMENT.offset, c);
          } else {
            SEGMENT.setPixelColor(data.startPos + i, c);
            SEGMENT.setPixelColor(start2ndEye   + i, c);
          }
        }
      }
      break;
    }
    case eyeState::blink: {
      // eyes-on but currently blinking state:
      // - wait until the blink time is over, then switch back to eyes-on

      if (strip.now >= data.blinkEndTime) {
        data.state = eyeState::on;
      }
      break;
    }
    case eyeState::initializeOff: {
      // initialize eyes-off state:
      // - select a duration
      // - immediately switch to eyes-off state

      const unsigned eyeOffTimeBase = SEGMENT.speed*128u;
      duration = eyeOffTimeBase + hw_random16(eyeOffTimeBase);
      data.duration = duration;
      data.state = eyeState::off;
      [[fallthrough]];
    }
    case eyeState::off: {
      // eyes-off state:
      // - not much to do here

      // If the user reduces the input while in this state, limit the duration.
      const unsigned eyeOffTimeBase = SEGMENT.speed*128u;
      duration = min(duration, (2u * eyeOffTimeBase));
      break;
    }
    case eyeState::count: {
      // Can't happen, not an actual state.
      data.state = eyeState::initializeOn;
      break;
    }
  }

  if (elapsedTime > duration) {
    // The current state duration is over, switch to the next state.
    switch (data.state) {
      case eyeState::initializeOn:
      case eyeState::on:
      case eyeState::blink:
        data.state = eyeState::initializeOff;
        break;
      case eyeState::initializeOff:
      case eyeState::off:
      case eyeState::count:
      default:
        data.state = eyeState::initializeOn;
        break;
    }
    data.startTime = strip.now;
  }
}
static const char _data_FX_MODE_HALLOWEEN_EYES[] PROGMEM = "Halloween Eyes@Eye off time,Eye on time,,,,,Overlay;!,!;!;12";


//Speed slider sets amount of LEDs lit, intensity sets unlit
void mode_static_pattern()
{
  unsigned lit = 1 + SEGMENT.speed;
  unsigned unlit = 1 + SEGMENT.intensity;
  bool drawingLit = true;
  unsigned cnt = 0;

  for (unsigned i = 0; i < SEGLEN; i++) {
    SEGMENT.setPixelColor(i, (drawingLit) ? SEGMENT.color_from_palette(i, true, PALETTE_SOLID_WRAP, 0) : SEGCOLOR(1));
    cnt++;
    if (cnt >= ((drawingLit) ? lit : unlit)) {
      cnt = 0;
      drawingLit = !drawingLit;
    }
  }
}
static const char _data_FX_MODE_STATIC_PATTERN[] PROGMEM = "Solid Pattern@Fg size,Bg size;Fg,!;!;;pal=0";


void mode_tri_static_pattern()
{
  unsigned segSize = (SEGMENT.intensity >> 5) +1;
  unsigned currSeg = 0;
  unsigned currSegCount = 0;

  for (unsigned i = 0; i < SEGLEN; i++) {
    if ( currSeg % 3 == 0 ) {
      SEGMENT.setPixelColor(i, SEGCOLOR(0));
    } else if( currSeg % 3 == 1) {
      SEGMENT.setPixelColor(i, SEGCOLOR(1));
    } else {
      SEGMENT.setPixelColor(i, SEGCOLOR(2));
    }
    currSegCount += 1;
    if (currSegCount >= segSize) {
      currSeg +=1;
      currSegCount = 0;
    }
  }
}
static const char _data_FX_MODE_TRI_STATIC_PATTERN[] PROGMEM = "Solid Pattern Tri@,Size;1,2,3;;;pal=0";


static void spots_base(uint16_t threshold)
{
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;
  if (!SEGMENT.check2) SEGMENT.fill(SEGCOLOR(1));

  unsigned maxZones = SEGLEN >> 2;
  unsigned zones = 1 + ((SEGMENT.intensity * maxZones) >> 8);
  unsigned zoneLen = SEGLEN / zones;
  unsigned offset = (SEGLEN - zones * zoneLen) >> 1;

  for (unsigned z = 0; z < zones; z++)
  {
    unsigned pos = offset + z * zoneLen;
    for (unsigned i = 0; i < zoneLen; i++)
    {
      unsigned wave = triwave16((i * 0xFFFF) / zoneLen);
      if (wave > threshold) {
        unsigned index = 0 + pos + i;
        unsigned s = (wave - threshold)*255 / (0xFFFF - threshold);
        SEGMENT.setPixelColor(index, color_blend(SEGMENT.color_from_palette(index, true, PALETTE_SOLID_WRAP, 0), SEGCOLOR(1), uint8_t(255-s)));
      }
    }
  }
}


//Intensity slider sets number of "lights", speed sets LEDs per light
void mode_spots()
{
  spots_base((255 - SEGMENT.speed) << 8);
}
static const char _data_FX_MODE_SPOTS[] PROGMEM = "Spots@Spread,Width,,,,,Overlay;!,!;!";


//Intensity slider sets number of "lights", LEDs per light fade in and out
void mode_spots_fade()
{
  unsigned counter = strip.now * ((SEGMENT.speed >> 2) +8);
  unsigned t = triwave16(counter);
  unsigned tr = (t >> 1) + (t >> 2);
  spots_base(tr);
}
static const char _data_FX_MODE_SPOTS_FADE[] PROGMEM = "Spots Fade@Spread,Width,,,,,Overlay;!,!;!";

//each needs 12 bytes
typedef struct Ball {
  unsigned long lastBounceTime;
  float impactVelocity;
  float height;
} ball;

/*
*  Bouncing Balls Effect
*/
void mode_bouncing_balls(void) {
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;
  //allocate segment data
  const unsigned strips = SEGMENT.nrOfVStrips(); // adapt for 2D
  const size_t maxNumBalls = 16;
  unsigned dataSize = sizeof(ball) * maxNumBalls;
  if (!SEGENV.allocateData(dataSize * strips)) FX_FALLBACK_STATIC; //allocation failed

  Ball* balls = reinterpret_cast<Ball*>(SEGENV.data);

  if (!SEGMENT.check2) SEGMENT.fill(SEGCOLOR(2) ? BLACK : SEGCOLOR(1));

  // virtualStrip idea by @ewowi (Ewoud Wijma)
  // requires virtual strip # to be embedded into upper 16 bits of index in setPixelColor()
  // the following functions will not work on virtual strips: fill(), fade_out(), fadeToBlack(), blur()
  struct virtualStrip {
    static void runStrip(size_t stripNr, Ball* balls) {
      // number of balls based on intensity setting to max of 7 (cycles colors)
      // non-chosen color is a random color
      unsigned numBalls = (SEGMENT.intensity * (maxNumBalls - 1)) / 255 + 1; // minimum 1 ball
      const float gravity = -9.81f; // standard value of gravity
      const bool hasCol2 = SEGCOLOR(2);
      const unsigned long time = strip.now;

      if (SEGENV.call == 0) {
        for (size_t i = 0; i < maxNumBalls; i++) balls[i].lastBounceTime = time;
      }

      for (size_t i = 0; i < numBalls; i++) {
        float timeSinceLastBounce = (time - balls[i].lastBounceTime)/((255-SEGMENT.speed)/64 +1);
        float timeSec = timeSinceLastBounce/1000.0f;
        balls[i].height = (0.5f * gravity * timeSec + balls[i].impactVelocity) * timeSec; // avoid use pow(x, 2) - its extremely slow !

        if (balls[i].height <= 0.0f) {
          balls[i].height = 0.0f;
          //damping for better effect using multiple balls
          float dampening = 0.9f - float(i)/float(numBalls * numBalls); // avoid use pow(x, 2) - its extremely slow !
          balls[i].impactVelocity = dampening * balls[i].impactVelocity;
          balls[i].lastBounceTime = time;

          if (balls[i].impactVelocity < 0.015f) {
            float impactVelocityStart = sqrtf(-2.0f * gravity) * hw_random8(5,11)/10.0f; // randomize impact velocity
            balls[i].impactVelocity = impactVelocityStart;
          }
        } else if (balls[i].height > 1.0f) {
          continue; // do not draw OOB ball
        }

        uint32_t color = SEGCOLOR(0);
        if (SEGMENT.palette) {
          color = SEGMENT.color_wheel(i*(256/MAX(numBalls, 8)));
        } else if (hasCol2) {
          color = SEGCOLOR(i % NUM_COLORS);
        }

        int pos = roundf(balls[i].height * (SEGLEN - 1));
        #ifdef WLED_USE_AA_PIXELS
        if (SEGLEN<32) SEGMENT.setPixelColor(indexToVStrip(pos, stripNr), color); // encode virtual strip into index
        else           SEGMENT.setPixelColor(balls[i].height + (stripNr+1)*10.0f, color);
        #else
        SEGMENT.setPixelColor(indexToVStrip(pos, stripNr), color); // encode virtual strip into index
        #endif
      }
    }
  };

  for (unsigned stripNr=0; stripNr<strips; stripNr++)
    virtualStrip::runStrip(stripNr, &balls[stripNr * maxNumBalls]);
}
static const char _data_FX_MODE_BOUNCINGBALLS[] PROGMEM = "Bouncing Balls@Gravity,# of balls,,,,,Overlay;!,!,!;!;1;m12=1"; //bar

#ifdef WLED_PS_DONT_REPLACE_1D_FX
/*
 *  bouncing balls on a track track Effect modified from Aircoookie's bouncing balls
 *  Courtesy of pjhatch (https://github.com/pjhatch)
 *  https://github.com/wled-dev/WLED/pull/1039
 */
// modified for balltrack mode
typedef struct RollingBall {
  unsigned long lastBounceUpdate;
  float mass; // could fix this to be = 1. if memory is an issue
  float velocity;
  float height;
} rball_t;

static void mode_rolling_balls(void) {
  //allocate segment data
  const unsigned maxNumBalls = 16; // 255/16 + 1
  unsigned dataSize = sizeof(rball_t) * maxNumBalls;
  if (!SEGENV.allocateData(dataSize)) FX_FALLBACK_STATIC; //allocation failed

  rball_t *balls = reinterpret_cast<rball_t *>(SEGENV.data);

  // number of balls based on intensity setting to max of 16 (cycles colors)
  // non-chosen color is a random color
  unsigned numBalls = SEGMENT.intensity/16 + 1;
  bool hasCol2 = SEGCOLOR(2);

  if (SEGENV.call == 0) {
    SEGMENT.fill(hasCol2 ? BLACK : SEGCOLOR(1));                    // start clean
    for (unsigned i = 0; i < maxNumBalls; i++) {
      balls[i].lastBounceUpdate = strip.now;
      balls[i].velocity = 20.0f * float(hw_random16(1000, 10000))/10000.0f;  // number from 1 to 10
      if (hw_random8()<128) balls[i].velocity = -balls[i].velocity;    // 50% chance of reverse direction
      balls[i].height = (float(hw_random16(0, 10000)) / 10000.0f);     // from 0. to 1.
      balls[i].mass   = (float(hw_random16(1000, 10000)) / 10000.0f);  // from .1 to 1.
    }
  }

  float cfac = float(scale8(8, 255-SEGMENT.speed) +1)*20000.0f; // this uses the Aircoookie conversion factor for scaling time using speed slider

  if (SEGMENT.check3) SEGMENT.fade_out(250); // 2-8 pixel trails (optional)
  else {
  	if (!SEGMENT.check2) SEGMENT.fill(hasCol2 ? BLACK : SEGCOLOR(1)); // don't fill with background color if user wants to see trails
  }

  for (unsigned i = 0; i < numBalls; i++) {
    float timeSinceLastUpdate = float((strip.now - balls[i].lastBounceUpdate))/cfac;
    float thisHeight = balls[i].height + balls[i].velocity * timeSinceLastUpdate; // this method keeps higher resolution
    // test if intensity level was increased and some balls are way off the track then put them back
    if (thisHeight < -0.5f || thisHeight > 1.5f) {
      thisHeight = balls[i].height = (float(hw_random16(0, 10000)) / 10000.0f); // from 0. to 1.
      balls[i].lastBounceUpdate = strip.now;
    }
    // check if reached ends of the strip
    if ((thisHeight <= 0.0f && balls[i].velocity < 0.0f) || (thisHeight >= 1.0f && balls[i].velocity > 0.0f)) {
      balls[i].velocity = -balls[i].velocity; // reverse velocity
      balls[i].lastBounceUpdate = strip.now;
      balls[i].height = thisHeight;
    }
    // check for collisions
    if (SEGMENT.check1) {
      for (unsigned j = i+1; j < numBalls; j++) {
        if (balls[j].velocity != balls[i].velocity) {
          //  tcollided + balls[j].lastBounceUpdate is acutal time of collision (this keeps precision with long to float conversions)
          float tcollided = (cfac*(balls[i].height - balls[j].height) +
                balls[i].velocity*float(balls[j].lastBounceUpdate - balls[i].lastBounceUpdate))/(balls[j].velocity - balls[i].velocity);

          if ((tcollided > 2.0f) && (tcollided < float(strip.now - balls[j].lastBounceUpdate))) { // 2ms minimum to avoid duplicate bounces
            balls[i].height = balls[i].height + balls[i].velocity*(tcollided + float(balls[j].lastBounceUpdate - balls[i].lastBounceUpdate))/cfac;
            balls[j].height = balls[i].height;
            balls[i].lastBounceUpdate = (unsigned long)(tcollided + 0.5f) + balls[j].lastBounceUpdate;
            balls[j].lastBounceUpdate = balls[i].lastBounceUpdate;
            float vtmp = balls[i].velocity;
            balls[i].velocity = ((balls[i].mass - balls[j].mass)*vtmp              + 2.0f*balls[j].mass*balls[j].velocity)/(balls[i].mass + balls[j].mass);
            balls[j].velocity = ((balls[j].mass - balls[i].mass)*balls[j].velocity + 2.0f*balls[i].mass*vtmp)             /(balls[i].mass + balls[j].mass);
            thisHeight = balls[i].height + balls[i].velocity*(strip.now - balls[i].lastBounceUpdate)/cfac;
          }
        }
      }
    }

    uint32_t color = SEGCOLOR(0);
    if (SEGMENT.palette) {
      //color = SEGMENT.color_wheel(i*(256/MAX(numBalls, 8)));
      color = SEGMENT.color_from_palette(i*255/numBalls, false, PALETTE_SOLID_WRAP, 0);
    } else if (hasCol2) {
      color = SEGCOLOR(i % NUM_COLORS);
    }

    if (thisHeight < 0.0f) thisHeight = 0.0f;
    if (thisHeight > 1.0f) thisHeight = 1.0f;
    unsigned pos = round(thisHeight * (SEGLEN - 1));
    SEGMENT.setPixelColor(pos, color);
    balls[i].lastBounceUpdate = strip.now;
    balls[i].height = thisHeight;
  }
}
static const char _data_FX_MODE_ROLLINGBALLS[] PROGMEM = "Rolling Balls@!,# of balls,,,,Collide,Overlay,Trails;!,!,!;!;1;m12=1"; //bar
#endif // WLED_PS_DONT_REPLACE_1D_FX


/*
/  Pac-Man by Bob Loeffler with help from @dedehai and @blazoncek
*   speed slider is for speed.
*   intensity slider is for selecting the number of power dots.
*   custom1 slider is for selecting the LED where the ghosts will start blinking blue.
*   custom2 slider is for blurring the LEDs in the segment.
*   custom3 slider is for selecting the # of ghosts (between 2 and 8).
*   check1 is for displaying White Dots that PacMan eats.  Enabled will show white dots.  Disabled will not show any white dots (all leds will be black).
*   check2 is for Smear mode (enabled will smear/persist the LED colors, disabled will not).
*   check3 is for the Compact Dots mode of displaying white dots.  Enabled will show white dots in every LED.  Disabled will show black LEDs between the white dots.
*   aux0 is used to keep track of the previous number of power dots in case the user selects a different number with the intensity slider.
*   aux1 is the main counter for timing.
*/
typedef struct PacManChars {
  signed    pos;
  signed    topPos;     // LED position of farthest PacMan has moved
  uint32_t  color;
  bool      direction;  // true = moving away from first LED
  bool      blue;       // used for ghosts only
  bool      eaten;      // used for power dots only
} pacmancharacters_t;

static void mode_pacman(void) {
  constexpr unsigned ORANGEYELLOW = 0xFFCC00;
  constexpr unsigned PURPLEISH    = 0xB000B0;
  constexpr unsigned ORANGEISH    = 0xFF8800;
  constexpr unsigned WHITEISH     = 0x999999;
  constexpr unsigned PACMAN = 0;   // PacMan is character[0]
  constexpr uint32_t ghostColors[] = {RED, PURPLEISH, CYAN, ORANGEISH};

  unsigned maxPowerDots = min(SEGLEN / 10U, 255U);  // cap the max so packed state fits in 8 bits
  unsigned numPowerDots = map(SEGMENT.intensity, 0, 255, 1, maxPowerDots);
  unsigned numGhosts = map(SEGMENT.custom3, 0, 31, 2, 8);
  bool smearMode = SEGMENT.check2;

  // Pack two 8-bit values into one 16-bit field (stored in SEGENV.aux0)
  uint16_t combined_value = uint16_t(((numPowerDots & 0xFF) << 8) | (numGhosts & 0xFF));
  if (combined_value != SEGENV.aux0) SEGENV.call = 0;  // Reinitialize on setting change
  SEGENV.aux0 = combined_value;

  // Allocate segment data
  unsigned dataSize = sizeof(pacmancharacters_t) * (numGhosts + maxPowerDots + 1);    // +1 is the PacMan character
  if (SEGLEN <= 16 + (2*numGhosts) || !SEGENV.allocateData(dataSize)) FX_FALLBACK_STATIC;
  pacmancharacters_t *character = reinterpret_cast<pacmancharacters_t *>(SEGENV.data);

  // Calculate when blue ghosts start blinking.
  // On first call (or after settings change), `topPos` is not known yet, so fall back to the full segment length in that case.
  int maxBlinkPos = (SEGENV.call == 0) ? (int)SEGLEN - 1 : character[PACMAN].topPos;
  if (maxBlinkPos < 20) maxBlinkPos = 20;
  int startBlinkingGhostsLED = (SEGLEN < 64)
    ? (int)SEGLEN / 3
    : map(SEGMENT.custom1, 0, 255, 20, maxBlinkPos);

  // Initialize characters on first call
  if (SEGENV.call == 0) {
    // Initialize PacMan
    character[PACMAN].color = YELLOW;
    character[PACMAN].pos = 0;
    character[PACMAN].topPos = 0;
    character[PACMAN].direction = true;
    character[PACMAN].blue = false;

    // Initialize ghosts with alternating colors
    for (int i = 1; i <= numGhosts; i++) {
      character[i].color = ghostColors[(i-1) % 4];
      character[i].pos = -2 * (i + 1);
      character[i].direction = true;
      character[i].blue = false;
    }

    // Initialize power dots
    for (int i = 0; i < numPowerDots; i++) {
      character[i + numGhosts + 1].color = ORANGEYELLOW;
      character[i + numGhosts + 1].eaten = false;
    }
    character[numGhosts + 1].pos = SEGLEN - 1;  // Last power dot at end
  }

  if (strip.now > SEGENV.step) {
    SEGENV.step = strip.now;
    SEGENV.aux1++;
  }

  // Clear background if not in smear mode
  if (!smearMode) SEGMENT.fill(BLACK);

  // Draw white dots in front of PacMan if option selected
  if (SEGMENT.check1) {
    int step = SEGMENT.check3 ? 1 : 2;  // Compact or spaced dots
    for (int i = SEGLEN - 1; i > character[PACMAN].topPos; i -= step) {
      SEGMENT.setPixelColor(i, WHITEISH);
    }
  }

  // Update power dot positions dynamically
  uint32_t everyXLeds = (((uint32_t)SEGLEN - 10U) << 8) / numPowerDots;    // Fixed-point spacing for power dots: use 32-bit math to avoid overflow on long segments.
  for (int i = 1; i < numPowerDots; i++) {
    character[i + numGhosts + 1].pos = 10 + ((i * everyXLeds) >> 8);
  }

  // Blink power dots every 10 ticks
  if (SEGENV.aux1 % 10 == 0) {
    uint32_t dotColor = (character[numGhosts + 1].color == ORANGEYELLOW) ? BLACK : ORANGEYELLOW;
    for (int i = 0; i < numPowerDots; i++) {
      character[i + numGhosts + 1].color = dotColor;
    }
  }

  // Blink blue ghosts when nearing start
  if (SEGENV.aux1 % 15 == 0 && character[1].blue && character[PACMAN].pos <= startBlinkingGhostsLED) {
    uint32_t ghostColor = (character[1].color == BLUE) ? WHITEISH : BLUE;
    for (int i = 1; i <= numGhosts; i++) {
      character[i].color = ghostColor;
    }
  }

  // Draw uneaten power dots
  for (int i = 0; i < numPowerDots; i++) {
    if (!character[i + numGhosts + 1].eaten && (unsigned)character[i + numGhosts + 1].pos < SEGLEN) {
      SEGMENT.setPixelColor(character[i + numGhosts + 1].pos, character[i + numGhosts + 1].color);
    }
  }

  // Check if PacMan ate a power dot
  for (int j = 0; j < numPowerDots; j++) {
    auto &dot = character[j + numGhosts + 1];
    if (character[PACMAN].pos == dot.pos && !dot.eaten) {
      // Reverse all characters - PacMan now chases ghosts
      for (int i = 0; i <= numGhosts; i++) {
        character[i].direction = false;
      }
      // Turn ghosts blue
      for (int i = 1; i <= numGhosts; i++) {
        character[i].color = BLUE;
        character[i].blue = true;
      }
      dot.eaten = true;
      break; // only one power dot per frame
    }
  }

  // Reset when PacMan reaches start with blue ghosts
  if (character[1].blue && character[PACMAN].pos <= 0) {
    // Reverse direction back
    for (int i = 0; i <= numGhosts; i++) {
      character[i].direction = true;
    }
    // Reset ghost colors
    for (int i = 1; i <= numGhosts; i++) {
      character[i].color = ghostColors[(i-1) % 4];
      character[i].blue = false;
    }
    // Reset power dots if last one was eaten
    if (character[numGhosts + 1].eaten) {
      for (int i = 0; i < numPowerDots; i++) {
        character[i + numGhosts + 1].eaten = false;
      }
      character[PACMAN].topPos = 0;    // set the top position of PacMan to LED 0 (beginning of the segment)
    }
  }

  // Update and draw characters based on speed setting
  bool updatePositions = (SEGENV.aux1 % map(SEGMENT.speed, 0, 255, 15, 1) == 0);

  // update positions of characters if it's time to do so
  if (updatePositions) {
    character[PACMAN].pos += character[PACMAN].direction ? 1 : -1;
    for (int i = 1; i <= numGhosts; i++) {
      character[i].pos += character[i].direction ? 1 : -1;
    }
  }

  // Draw PacMan
  if ((unsigned)character[PACMAN].pos < SEGLEN) {
    SEGMENT.setPixelColor(character[PACMAN].pos, character[PACMAN].color);
  }

  // Draw ghosts
  for (int i = 1; i <= numGhosts; i++) {
    if ((unsigned)character[i].pos < SEGLEN) {
      SEGMENT.setPixelColor(character[i].pos, character[i].color);
    }
  }

  // Track farthest position of PacMan
  if (character[PACMAN].topPos < character[PACMAN].pos) {
    character[PACMAN].topPos = character[PACMAN].pos;
  }

  SEGMENT.blur(SEGMENT.custom2>>1);
}
static const char _data_FX_MODE_PACMAN[] PROGMEM = "PacMan@Speed,# of PowerDots,Blink distance,Blur,# of Ghosts,Dots,Smear,Compact;;!;1;m12=0,sx=192,ix=64,c1=64,c2=0,c3=12,o1=1,o2=0";


/*
* Sinelon stolen from FASTLED examples
*/
static void sinelon_base(bool dual, bool rainbow=false) {
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;
  SEGMENT.fade_out(SEGMENT.intensity);
  unsigned pos = beatsin16_t(SEGMENT.speed/10,0,SEGLEN-1);
  if (SEGENV.call == 0) SEGENV.aux0 = pos;
  uint32_t color1 = SEGMENT.color_from_palette(pos, true, false, 0);
  uint32_t color2 = SEGCOLOR(2);
  if (rainbow) {
    color1 = SEGMENT.color_wheel((pos & 0x07) * 32);
  }
  SEGMENT.setPixelColor(pos, color1);
  if (dual) {
    if (!color2) color2 = SEGMENT.color_from_palette(pos, true, false, 0);
    if (rainbow) color2 = color1; //rainbow
    SEGMENT.setPixelColor(SEGLEN-1-pos, color2);
  }
  if (SEGENV.aux0 != pos) {
    if (SEGENV.aux0 < pos) {
      for (unsigned i = SEGENV.aux0; i < pos ; i++) {
        SEGMENT.setPixelColor(i, color1);
        if (dual) SEGMENT.setPixelColor(SEGLEN-1-i, color2);
      }
    } else {
      for (unsigned i = SEGENV.aux0; i > pos ; i--) {
        SEGMENT.setPixelColor(i, color1);
        if (dual) SEGMENT.setPixelColor(SEGLEN-1-i, color2);
      }
    }
    SEGENV.aux0 = pos;
  }
}


void mode_sinelon(void) {
  sinelon_base(false);
}
static const char _data_FX_MODE_SINELON[] PROGMEM = "Sinelon@!,Trail;!,!,!;!";


void mode_sinelon_dual(void) {
  sinelon_base(true);
}
static const char _data_FX_MODE_SINELON_DUAL[] PROGMEM = "Sinelon Dual@!,Trail;!,!,!;!";


void mode_sinelon_rainbow(void) {
  sinelon_base(false, true);
}
static const char _data_FX_MODE_SINELON_RAINBOW[] PROGMEM = "Sinelon Rainbow@!,Trail;,,!;!";

// utility function that will add random glitter to SEGMENT
void glitter_base(uint8_t intensity, uint32_t col = ULTRAWHITE) {
  if (intensity > hw_random8()) SEGMENT.setPixelColor(hw_random16(SEGLEN), col);
}

//Glitter with palette background, inspired by https://gist.github.com/kriegsman/062e10f7f07ba8518af6
void mode_glitter()
{
  if (!SEGMENT.check2) { // use "* Color 1" palette for solid background (replacing "Solid glitter")
    unsigned counter = 0;
    if (SEGMENT.speed != 0) {
      counter = (strip.now * ((SEGMENT.speed >> 3) +1)) & 0xFFFF;
      counter = counter >> 8;
    }

    bool noWrap = (paletteBlend == 2 || (paletteBlend == 0 && SEGMENT.speed == 0));
    for (unsigned i = 0; i < SEGLEN; i++) {
      unsigned colorIndex = (i * 255 / SEGLEN) - counter;
      if (noWrap) colorIndex = map(colorIndex, 0, 255, 0, 240); //cut off blend at palette "end"
      SEGMENT.setPixelColor(i, SEGMENT.color_from_palette(colorIndex, false, true, 255));
    }
  }
  glitter_base(SEGMENT.intensity, SEGCOLOR(2) ? SEGCOLOR(2) : ULTRAWHITE);
}
static const char _data_FX_MODE_GLITTER[] PROGMEM = "Glitter@!,!,,,,,Overlay;,,Glitter color;!;;pal=11,m12=0"; //pixels


//Solid colour background with glitter (can be replaced by Glitter)
void mode_solid_glitter()
{
  SEGMENT.fill(SEGCOLOR(0));
  glitter_base(SEGMENT.intensity, SEGCOLOR(2) ? SEGCOLOR(2) : ULTRAWHITE);
}
static const char _data_FX_MODE_SOLID_GLITTER[] PROGMEM = "Solid Glitter@,!;Bg,,Glitter color;;;m12=0";

//each needs 20 bytes
//Spark type is used for popcorn, 1D fireworks, and drip
typedef struct Spark {
  float pos, posX;
  float vel, velX;
  uint16_t col;
  uint8_t colIndex;
} spark;

#define maxNumPopcorn 21 // max 21 on 16 segment ESP8266
/*
*  POPCORN
*  modified from https://github.com/kitesurfer1404/WS2812FX/blob/master/src/custom/Popcorn.h
*/
void mode_popcorn(void) {
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;
  //allocate segment data
  unsigned strips = SEGMENT.nrOfVStrips();
  unsigned usablePopcorns = maxNumPopcorn;
  if (usablePopcorns * strips * sizeof(spark) > FAIR_DATA_PER_SEG) usablePopcorns = FAIR_DATA_PER_SEG / (strips * sizeof(spark)) + 1; // at least 1 popcorn per vstrip
  unsigned dataSize = sizeof(spark) * usablePopcorns; // on a matrix 64x64 this could consume a little less than 27kB when Bar expansion is used
  if (!SEGENV.allocateData(dataSize * strips)) FX_FALLBACK_STATIC; //allocation failed

  Spark* popcorn = reinterpret_cast<Spark*>(SEGENV.data);

  bool hasCol2 = SEGCOLOR(2);
  if (!SEGMENT.check2) SEGMENT.fill(hasCol2 ? BLACK : SEGCOLOR(1));

  struct virtualStrip {
    static void runStrip(uint16_t stripNr, Spark* popcorn, unsigned usablePopcorns) {
      float gravity = -0.0001f - (SEGMENT.speed/200000.0f); // m/s/s
      gravity *= SEGLEN;

      unsigned numPopcorn = SEGMENT.intensity * usablePopcorns / 255;
      if (numPopcorn == 0) numPopcorn = 1;

      for (unsigned i = 0; i < numPopcorn; i++) {
        if (popcorn[i].pos >= 0.0f) { // if kernel is active, update its position
          popcorn[i].pos += popcorn[i].vel;
          popcorn[i].vel += gravity;
        } else { // if kernel is inactive, randomly pop it
          if (hw_random8() < 2) { // POP!!!
            popcorn[i].pos = 0.01f;

            unsigned peakHeight = 128 + hw_random8(128); //0-255
            peakHeight = (peakHeight * (SEGLEN -1)) >> 8;
            popcorn[i].vel = sqrtf(-2.0f * gravity * peakHeight);

            if (SEGMENT.palette)
            {
              popcorn[i].colIndex = hw_random8();
            } else {
              byte col = hw_random8(0, NUM_COLORS);
              if (!SEGCOLOR(2) || !SEGCOLOR(col)) col = 0;
              popcorn[i].colIndex = col;
            }
          }
        }
        if (popcorn[i].pos >= 0.0f) { // draw now active popcorn (either active before or just popped)
          uint32_t col = SEGMENT.color_wheel(popcorn[i].colIndex);
          if (!SEGMENT.palette && popcorn[i].colIndex < NUM_COLORS) col = SEGCOLOR(popcorn[i].colIndex);
          unsigned ledIndex = popcorn[i].pos;
          if (ledIndex < SEGLEN) SEGMENT.setPixelColor(indexToVStrip(ledIndex, stripNr), col);
        }
      }
    }
  };

  for (unsigned stripNr=0; stripNr<strips; stripNr++)
    virtualStrip::runStrip(stripNr, &popcorn[stripNr * usablePopcorns], usablePopcorns);
}
static const char _data_FX_MODE_POPCORN[] PROGMEM = "Popcorn@!,!,,,,,Overlay;!,!,!;!;;m12=1"; //bar

//values close to 100 produce 5Hz flicker, which looks very candle-y
//Inspired by https://github.com/avanhanegem/ArduinoCandleEffectNeoPixel
//and https://cpldcpu.wordpress.com/2016/01/05/reverse-engineering-a-real-candle/

void candle(bool multi)
{
  if (multi && SEGLEN > 1) {
    //allocate segment data
    unsigned dataSize = sizeof(uint32_t) + max(1, (int)SEGLEN -1) *3;
    if (!SEGENV.allocateData(dataSize)) candle(false); //allocation failed
  } else {
    unsigned dataSize = sizeof(uint32_t); // for last call timestamp
    if (!SEGENV.allocateData(dataSize)) FX_FALLBACK_STATIC; //allocation failed
  }
  uint32_t* lastcall = reinterpret_cast<uint32_t*>(SEGENV.data);
  uint8_t*  candleData = reinterpret_cast<uint8_t*>(SEGENV.data + sizeof(uint32_t)); // only used for multi-candle

  //limit update rate
  if (strip.now - *lastcall < FRAMETIME_FIXED) return;
  *lastcall = strip.now;

  //max. flicker range controlled by intensity
  unsigned valrange = SEGMENT.intensity;
  unsigned rndval = valrange >> 1; //max 127

  //step (how much to move closer to target per frame) coarsely set by speed
  unsigned speedFactor = 4;
  if (SEGMENT.speed > 252) { //epilepsy
    speedFactor = 1;
  } else if (SEGMENT.speed > 99) { //regular candle (mode called every ~25 ms, so 4 frames to have a new target every 100ms)
    speedFactor = 2;
  } else if (SEGMENT.speed > 49) { //slower fade
    speedFactor = 3;
  } //else 4 (slowest)

  unsigned numCandles = (multi) ? SEGLEN : 1;

  for (unsigned i = 0; i < numCandles; i++)
  {
    unsigned d = 0; //data location

    unsigned s = SEGENV.aux0, s_target = SEGENV.aux1, fadeStep = SEGENV.step;
    if (i > 0) {
      d = (i-1) *3;
      s = candleData[d]; s_target = candleData[d+1]; fadeStep = candleData[d+2];
    }
    if (fadeStep == 0) { //init vals
      s = 128; s_target = 130 + hw_random8(4); fadeStep = 1;
    }

    bool newTarget = false;
    if (s_target > s) { //fade up
      s = qadd8(s, fadeStep);
      if (s >= s_target) newTarget = true;
    } else {
      s = qsub8(s, fadeStep);
      if (s <= s_target) newTarget = true;
    }

    if (newTarget) {
      s_target = hw_random8(rndval) + hw_random8(rndval); //between 0 and rndval*2 -2 = 252
      if (s_target < (rndval >> 1)) s_target = (rndval >> 1) + hw_random8(rndval);
      unsigned offset = (255 - valrange);
      s_target += offset;

      unsigned dif = (s_target > s) ? s_target - s : s - s_target;

      fadeStep = dif >> speedFactor;
      if (fadeStep == 0) fadeStep = 1;
    }

    if (i > 0) {
      SEGMENT.setPixelColor(i, color_blend(SEGCOLOR(1), SEGMENT.color_from_palette(i, true, PALETTE_SOLID_WRAP, 0), uint8_t(s)));
      candleData[d] = s; candleData[d+1] = s_target; candleData[d+2] = fadeStep;
    } else {
      for (unsigned j = 0; j < SEGLEN; j++) {
        SEGMENT.setPixelColor(j, color_blend(SEGCOLOR(1), SEGMENT.color_from_palette(j, true, PALETTE_SOLID_WRAP, 0), uint8_t(s)));
      }

      SEGENV.aux0 = s; SEGENV.aux1 = s_target; SEGENV.step = fadeStep;
    }
  }
}


void mode_candle()
{
  candle(false);
}
static const char _data_FX_MODE_CANDLE[] PROGMEM = "Candle@!,!;!,!;!;01;sx=96,ix=224,pal=0";


void mode_candle_multi()
{
  candle(true);
}
static const char _data_FX_MODE_CANDLE_MULTI[] PROGMEM = "Candle Multi@!,!;!,!;!;;sx=96,ix=224,pal=0";

#ifdef WLED_PS_DONT_REPLACE_1D_FX
/*
/ Fireworks in starburst effect
/ based on the video: https://www.reddit.com/r/arduino/comments/c3sd46/i_made_this_fireworks_effect_for_my_led_strips/
/ Speed sets frequency of new starbursts, intensity is the intensity of the burst
*/
#ifdef ESP8266
  #define STARBURST_MAX_FRAG   8 //52 bytes / star
#else
  #define STARBURST_MAX_FRAG  10 //60 bytes / star
#endif
//each needs 20+STARBURST_MAX_FRAG*4 bytes
typedef struct particle {
  CRGB     color;
  uint32_t birth  =0;
  uint32_t last   =0;
  float    vel    =0;
  uint16_t pos    =-1;
  float    fragment[STARBURST_MAX_FRAG];
} star;

void mode_starburst(void) {
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;
  unsigned maxData = FAIR_DATA_PER_SEG; //ESP8266: 256 ESP32: 640
  unsigned segs = strip.getActiveSegmentsNum();
  if (segs <= (strip.getMaxSegments() /2)) maxData *= 2; //ESP8266: 512 if <= 8 segs ESP32: 1280 if <= 16 segs
  if (segs <= (strip.getMaxSegments() /4)) maxData *= 2; //ESP8266: 1024 if <= 4 segs ESP32: 2560 if <= 8 segs
  unsigned maxStars = maxData / sizeof(star); //ESP8266: max. 4/9/19 stars/seg, ESP32: max. 10/21/42 stars/seg

  unsigned numStars = 1 + (SEGLEN >> 3);
  if (numStars > maxStars) numStars = maxStars;
  unsigned dataSize = sizeof(star) * numStars;

  if (!SEGENV.allocateData(dataSize)) FX_FALLBACK_STATIC; //allocation failed

  uint32_t it = strip.now;

  star* stars = reinterpret_cast<star*>(SEGENV.data);

  float          maxSpeed                = 375.0f;  // Max velocity
  float          particleIgnition        = 250.0f;  // How long to "flash"
  float          particleFadeTime        = 1500.0f; // Fade out time

  for (unsigned j = 0; j < numStars; j++)
  {
    // speed to adjust chance of a burst, max is nearly always.
    if (hw_random8((144-(SEGMENT.speed >> 1))) == 0 && stars[j].birth == 0)
    {
      // Pick a random color and location.
      unsigned startPos = hw_random16(SEGLEN-1);
      float multiplier = (float)(hw_random8())/255.0f * 1.0f;

      stars[j].color = CRGB(SEGMENT.color_wheel(hw_random8()));
      stars[j].pos = startPos;
      stars[j].vel = maxSpeed * (float)(hw_random8())/255.0f * multiplier;
      stars[j].birth = it;
      stars[j].last = it;
      // more fragments means larger burst effect
      int num = hw_random8(3,6 + (SEGMENT.intensity >> 5));

      for (int i=0; i < STARBURST_MAX_FRAG; i++) {
        if (i < num) stars[j].fragment[i] = startPos;
        else stars[j].fragment[i] = -1;
      }
    }
  }

  if (!SEGMENT.check2) SEGMENT.fill(SEGCOLOR(1));

  for (unsigned j=0; j<numStars; j++)
  {
    if (stars[j].birth != 0) {
      float dt = (it-stars[j].last)/1000.0;

      for (int i=0; i < STARBURST_MAX_FRAG; i++) {
        int var = i >> 1;

        if (stars[j].fragment[i] > 0) {
          //all fragments travel right, will be mirrored on other side
          stars[j].fragment[i] += stars[j].vel * dt * (float)var/3.0;
        }
      }
      stars[j].last = it;
      stars[j].vel -= 3*stars[j].vel*dt;
    }

    CRGB c = stars[j].color;

    // If the star is brand new, it flashes white briefly.
    // Otherwise it just fades over time.
    float fade = 0.0f;
    float age = it-stars[j].birth;

    if (age < particleIgnition) {
      c = CRGB(color_blend(WHITE, RGBW32(c.r,c.g,c.b,0), uint8_t(254.5f*((age / particleIgnition)))));
    } else {
      // Figure out how much to fade and shrink the star based on
      // its age relative to its lifetime
      if (age > particleIgnition + particleFadeTime) {
        fade = 1.0f;                  // Black hole, all faded out
        stars[j].birth = 0;
        c = CRGB(SEGCOLOR(1));
      } else {
        age -= particleIgnition;
        fade = (age / particleFadeTime);  // Fading star
        c = CRGB(color_blend(RGBW32(c.r,c.g,c.b,0), SEGCOLOR(1), uint8_t(254.5f*fade)));
      }
    }

    float particleSize = (1.0f - fade) * 2.0f;

    for (size_t index=0; index < STARBURST_MAX_FRAG*2; index++) {
      bool mirrored = index & 0x1;
      unsigned i = index >> 1;
      if (stars[j].fragment[i] > 0) {
        float loc = stars[j].fragment[i];
        if (mirrored) loc -= (loc-stars[j].pos)*2;
        unsigned start = loc - particleSize;
        unsigned end = loc + particleSize;
        if (start < 0) start = 0;
        if (start == end) end++;
        if (end > SEGLEN) end = SEGLEN;
        for (unsigned p = start; p < end; p++) {
          SEGMENT.setPixelColor(p, c);
        }
      }
    }
  }
}
#undef STARBURST_MAX_FRAG
static const char _data_FX_MODE_STARBURST[] PROGMEM = "Fireworks Starburst@Chance,Fragments,,,,,Overlay;,!;!;;pal=11,m12=0";
#endif // WLED_PS_DONT_REPLACE_1DFX

#if defined(WLED_PS_DONT_REPLACE_1D_FX) || defined(WLED_PS_DONT_REPLACE_2D_FX)
/*
 * Exploding fireworks effect
 * adapted from: http://www.anirama.com/1000leds/1d-fireworks/
 * adapted for 2D WLED by blazoncek (Blaz Kristan (AKA blazoncek))
 */
void mode_exploding_fireworks(void)
{
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;
  const int cols = SEGMENT.is2D() ? SEG_W : 1;
  const int rows = SEGMENT.is2D() ? SEG_H : SEGLEN;

  //allocate segment data
  unsigned maxData = FAIR_DATA_PER_SEG; //ESP8266: 256 ESP32: 640
  unsigned segs = strip.getActiveSegmentsNum();
  if (segs <= (strip.getMaxSegments() /2)) maxData *= 2; //ESP8266: 512 if <= 8 segs ESP32: 1280 if <= 16 segs
  if (segs <= (strip.getMaxSegments() /4)) maxData *= 2; //ESP8266: 1024 if <= 4 segs ESP32: 2560 if <= 8 segs
  int maxSparks = maxData / sizeof(spark); //ESP8266: max. 21/42/85 sparks/seg, ESP32: max. 53/106/213 sparks/seg

  unsigned numSparks = min(5 + ((rows*cols) >> 1), maxSparks);
  unsigned dataSize = sizeof(spark) * numSparks;
  if (!SEGENV.allocateData(dataSize + sizeof(float))) FX_FALLBACK_STATIC; //allocation failed
  float *dying_gravity = reinterpret_cast<float*>(SEGENV.data + dataSize);

  if (dataSize != SEGENV.aux1) { //reset to flare if sparks were reallocated (it may be good idea to reset segment if bounds change)
    *dying_gravity = 0.0f;
    SEGENV.aux0 = 0;
    SEGENV.aux1 = dataSize;
  }

  SEGMENT.fade_out(252);

  Spark* sparks = reinterpret_cast<Spark*>(SEGENV.data);
  Spark* flare = sparks; //first spark is flare data

  float gravity = -0.0004f - (SEGMENT.speed/800000.0f); // m/s/s
  gravity *= rows;

  if (SEGENV.aux0 < 2) { //FLARE
    if (SEGENV.aux0 == 0) { //init flare
      flare->pos = 0;
      flare->posX = SEGMENT.is2D() ? hw_random16(2,cols-3) : (SEGMENT.intensity > hw_random8()); // will enable random firing side on 1D
      unsigned peakHeight = 75 + hw_random8(180); //0-255
      peakHeight = (peakHeight * (rows -1)) >> 8;
      flare->vel = sqrtf(-2.0f * gravity * peakHeight);
      flare->velX = SEGMENT.is2D() ? (hw_random8(9)-4)/64.0f : 0; // no X velocity on 1D
      flare->col = 255; //brightness
      SEGENV.aux0 = 1;
    }

    // launch
    if (flare->vel > 12 * gravity) {
      // flare
      if (SEGMENT.is2D()) SEGMENT.setPixelColorXY(unsigned(flare->posX), rows - uint16_t(flare->pos) - 1, flare->col, flare->col, flare->col);
      else                SEGMENT.setPixelColor((flare->posX > 0.0f) ? rows - int(flare->pos) - 1 : int(flare->pos), flare->col, flare->col, flare->col);
      flare->pos  += flare->vel;
      flare->pos  = constrain(flare->pos, 0, rows-1);
      if (SEGMENT.is2D()) {
        flare->posX += flare->velX;
        flare->posX = constrain(flare->posX, 0, cols-1);
      }
      flare->vel  += gravity;
      flare->col  -= 2;
    } else {
      SEGENV.aux0 = 2;  // ready to explode
    }
  } else if (SEGENV.aux0 < 4) {
    /*
     * Explode!
     *
     * Explosion happens where the flare ended.
     * Size is proportional to the height.
     */
    unsigned nSparks = flare->pos + hw_random8(4);
    nSparks = std::max(nSparks, 4U);  // This is not a standard constrain; numSparks is not guaranteed to be at least 4
    nSparks = std::min(nSparks, numSparks);

    // initialize sparks
    if (SEGENV.aux0 == 2) {
      for (unsigned i = 1; i < nSparks; i++) {
        sparks[i].pos  = flare->pos;
        sparks[i].posX = flare->posX;
        sparks[i].vel  = (float(hw_random16(20001)) / 10000.0f) - 0.9f; // from -0.9 to 1.1
        sparks[i].vel *= rows<32 ? 0.5f : 1; // reduce velocity for smaller strips
        sparks[i].velX = SEGMENT.is2D() ? (float(hw_random16(20001)) / 10000.0f) - 1.0f : 0; // from -1 to 1
        sparks[i].col  = 345;//abs(sparks[i].vel * 750.0); // set colors before scaling velocity to keep them bright
        //sparks[i].col = constrain(sparks[i].col, 0, 345);
        sparks[i].colIndex = hw_random8();
        sparks[i].vel  *= flare->pos/rows; // proportional to height
        sparks[i].velX *= SEGMENT.is2D() ? flare->posX/cols : 0; // proportional to width
        sparks[i].vel  *= -gravity *50;
      }
      //sparks[1].col = 345; // this will be our known spark
      *dying_gravity = gravity/2;
      SEGENV.aux0 = 3;
    }

    if (sparks[1].col > 4) {//&& sparks[1].pos > 0) { // as long as our known spark is lit, work with all the sparks
      for (unsigned i = 1; i < nSparks; i++) {
        sparks[i].pos  += sparks[i].vel;
        sparks[i].posX += sparks[i].velX;
        sparks[i].vel  += *dying_gravity;
        sparks[i].velX += SEGMENT.is2D() ? *dying_gravity : 0;
        if (sparks[i].col > 3) sparks[i].col -= 4;

        if (sparks[i].pos > 0 && sparks[i].pos < rows) {
          if (SEGMENT.is2D() && !(sparks[i].posX >= 0 && sparks[i].posX < cols)) continue;
          unsigned prog = sparks[i].col;
          uint32_t spColor = (SEGMENT.palette) ? SEGMENT.color_wheel(sparks[i].colIndex) : SEGCOLOR(0);
          CRGBW c = BLACK; //HeatColor(sparks[i].col);
          if (prog > 300) { //fade from white to spark color
            c = color_blend(spColor, WHITE, uint8_t((prog - 300)*5));
          } else if (prog > 45) { //fade from spark color to black
            c = color_blend(BLACK, spColor, uint8_t(prog - 45));
            unsigned cooling = (300 - prog) >> 5;
            c.g = qsub8(c.g, cooling);
            c.b = qsub8(c.b, cooling * 2);
          }
          if (SEGMENT.is2D()) SEGMENT.setPixelColorXY(int(sparks[i].posX), rows - int(sparks[i].pos) - 1, c);
          else                SEGMENT.setPixelColor(int(sparks[i].posX) ? rows - int(sparks[i].pos) - 1 : int(sparks[i].pos), c);
        }
      }
      if (SEGMENT.check3) SEGMENT.blur(16);
      *dying_gravity *= .8f; // as sparks burn out they fall slower
    } else {
      SEGENV.aux0 = 6 + hw_random8(10); //wait for this many frames
    }
  } else {
    SEGENV.aux0--;
    if (SEGENV.aux0 < 4) {
      SEGENV.aux0 = 0; //back to flare
    }
  }
}
#undef MAX_SPARKS
static const char _data_FX_MODE_EXPLODING_FIREWORKS[] PROGMEM = "Fireworks 1D@Gravity,Firing side;!,!;!;12;pal=11,ix=128";
#endif // WLED_PS_DONT_REPLACE_x_FX

/*
 * Drip Effect
 * ported of: https://www.youtube.com/watch?v=sru2fXh4r7k
 */
void mode_drip(void)
{
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;
  //allocate segment data
  unsigned strips = SEGMENT.nrOfVStrips();
  const int maxNumDrops = 4;
  unsigned dataSize = sizeof(spark) * maxNumDrops;
  if (!SEGENV.allocateData(dataSize * strips)) FX_FALLBACK_STATIC; //allocation failed
  Spark* drops = reinterpret_cast<Spark*>(SEGENV.data);

  if (!SEGMENT.check2) SEGMENT.fill(SEGCOLOR(1));

  struct virtualStrip {
    static void runStrip(uint16_t stripNr, Spark* drops) {

      unsigned numDrops = 1 + (SEGMENT.intensity >> 6); // 255>>6 = 3

      float gravity = -0.0005f - (SEGMENT.speed/50000.0f);
      gravity *= max(1, (int)SEGLEN-1);
      int sourcedrop = 12;

      for (unsigned j=0;j<numDrops;j++) {
        if (drops[j].colIndex == 0) { //init
          drops[j].pos = SEGLEN-1;    // start at end
          drops[j].vel = 0;           // speed
          drops[j].col = sourcedrop;  // brightness
          drops[j].colIndex = 1;      // drop state (0 init, 1 forming, 2 falling, 5 bouncing)
        }

        SEGMENT.setPixelColor(indexToVStrip(SEGLEN-1, stripNr), color_blend(BLACK,SEGCOLOR(0), uint8_t(sourcedrop)));// water source
        if (drops[j].colIndex==1) {
          if (drops[j].col>255) drops[j].col=255;
          SEGMENT.setPixelColor(indexToVStrip(uint16_t(drops[j].pos), stripNr), color_blend(BLACK,SEGCOLOR(0),uint8_t(drops[j].col)));

          drops[j].col += map(SEGMENT.speed, 0, 255, 1, 6); // swelling

          if (hw_random8() < drops[j].col/10) {               // random drop
            drops[j].colIndex=2;               //fall
            drops[j].col=255;
          }
        }
        if (drops[j].colIndex > 1) {           // falling
          if (drops[j].pos > 0) {              // fall until end of segment
            drops[j].pos += drops[j].vel;
            if (drops[j].pos < 0) drops[j].pos = 0;
            drops[j].vel += gravity;           // gravity is negative

            for (int i=1;i<7-drops[j].colIndex;i++) { // some minor math so we don't expand bouncing droplets
              unsigned pos = constrain(unsigned(drops[j].pos) +i, 0, SEGLEN-1); //this is BAD, returns a pos >= SEGLEN occasionally
              SEGMENT.setPixelColor(indexToVStrip(pos, stripNr), color_blend(BLACK,SEGCOLOR(0),uint8_t(drops[j].col/i))); //spread pixel with fade while falling
            }

            if (drops[j].colIndex > 2) {       // during bounce, some water is on the floor
              SEGMENT.setPixelColor(indexToVStrip(0, stripNr), color_blend(SEGCOLOR(0),BLACK,uint8_t(drops[j].col)));
            }
          } else {                             // we hit bottom
            if (drops[j].colIndex > 2) {       // already hit once, so back to forming
              drops[j].colIndex = 0;
              drops[j].col = sourcedrop;

            } else {

              if (drops[j].colIndex==2) {      // init bounce
                drops[j].vel = -drops[j].vel/4;// reverse velocity with damping
                drops[j].pos += drops[j].vel;
              }
              drops[j].col = sourcedrop*2;
              drops[j].colIndex = 5;           // bouncing
            }
          }
        }
      }
    }
  };

  for (unsigned stripNr=0; stripNr<strips; stripNr++)
    virtualStrip::runStrip(stripNr, &drops[stripNr*maxNumDrops]);
}
static const char _data_FX_MODE_DRIP[] PROGMEM = "Drip@Gravity,# of drips,,,,,Overlay;!,!;!;;m12=1"; //bar

/*
 * Tetris or Stacking (falling bricks) Effect
 * by Blaz Kristan (AKA blazoncek) (https://github.com/blazoncek, https://blaz.at/home)
 */
//20 bytes
typedef struct Tetris {
  float    pos;
  float    speed;
  uint8_t  col;   // color index
  uint16_t brick; // brick size in pixels
  uint16_t stack; // stack size in pixels
  uint32_t step;  // 2D-fication of SEGENV.step (state)
} tetris;

void mode_tetrix(void) {
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;
  unsigned strips = SEGMENT.nrOfVStrips(); // allow running on virtual strips (columns in 2D segment)
  unsigned dataSize = sizeof(tetris);
  if (!SEGENV.allocateData(dataSize * strips)) FX_FALLBACK_STATIC; //allocation failed
  Tetris* drops = reinterpret_cast<Tetris*>(SEGENV.data);

  //if (SEGENV.call == 0) SEGMENT.fill(SEGCOLOR(1));  // will fill entire segment (1D or 2D), then use drop->step = 0 below

  // virtualStrip idea by @ewowi (Ewoud Wijma)
  // requires virtual strip # to be embedded into upper 16 bits of index in setPixelcolor()
  // the following functions will not work on virtual strips: fill(), fade_out(), fadeToBlack(), blur()
  struct virtualStrip {
    static void runStrip(size_t stripNr, Tetris *drop) {
      // initialize dropping on first call or segment full
      if (SEGENV.call == 0) {
        drop->stack = 0;                  // reset brick stack size
        drop->step = strip.now + 2000;     // start by fading out strip
        if (SEGMENT.check1) drop->col = 0;// use only one color from palette
      }

      if (drop->step == 0) {              // init brick
        // speed calculation: a single brick should reach bottom of strip in X seconds
        // if the speed is set to 1 this should take 5s and at 255 it should take 0.25s
        // as this is dependant on SEGLEN it should be taken into account and the fact that effect runs every FRAMETIME s
        int speed = SEGMENT.speed ? SEGMENT.speed : hw_random8(1,255);
        speed = map(speed, 1, 255, 5000, 250); // time taken for full (SEGLEN) drop
        drop->speed = float(SEGLEN * FRAMETIME) / float(speed); // set speed
        drop->pos   = SEGLEN;             // start at end of segment (no need to subtract 1)
        if (!SEGMENT.check1) drop->col = hw_random8(0,15)<<4;   // limit color choices so there is enough HUE gap
        drop->step  = 1;                  // drop state (0 init, 1 forming, 2 falling)
        drop->brick = (SEGMENT.intensity ? (SEGMENT.intensity>>5)+1 : hw_random8(1,5)) * (1+(SEGLEN>>6));  // size of brick
      }

      if (drop->step == 1) {              // forming
        if (hw_random8()>>6) {               // random drop
          drop->step = 2;                 // fall
        }
      }

      if (drop->step == 2) {              // falling
        if (drop->pos > drop->stack) {    // fall until top of stack
          drop->pos -= drop->speed;       // may add gravity as: speed += gravity
          if (int(drop->pos) < int(drop->stack)) drop->pos = drop->stack;
          for (unsigned i = unsigned(drop->pos); i < SEGLEN; i++) {
            uint32_t col = i < unsigned(drop->pos)+drop->brick ? SEGMENT.color_from_palette(drop->col, false, false, 0) : SEGCOLOR(1);
            SEGMENT.setPixelColor(indexToVStrip(i, stripNr), col);
          }
        } else {                          // we hit bottom
          drop->step = 0;                 // proceed with next brick, go back to init
          drop->stack += drop->brick;     // increase the stack size
          if (drop->stack >= SEGLEN) drop->step = strip.now + 2000; // fade out stack
        }
      }

      if (drop->step > 2) {               // fade strip
        drop->brick = 0;                  // reset brick size (no more growing)
        if (drop->step > strip.now) {
          // allow fading of virtual strip
          for (unsigned i = 0; i < SEGLEN; i++) SEGMENT.blendPixelColor(indexToVStrip(i, stripNr), SEGCOLOR(1), 25); // 10% blend
        } else {
          drop->stack = 0;                // reset brick stack size
          drop->step = 0;                 // proceed with next brick
          if (SEGMENT.check1) drop->col += 8;   // gradually increase palette index
        }
      }
    }
  };

  for (unsigned stripNr=0; stripNr<strips; stripNr++)
    virtualStrip::runStrip(stripNr, &drops[stripNr]);
}
static const char _data_FX_MODE_TETRIX[] PROGMEM = "Tetrix@!,Width,,,,One color;!,!;!;;sx=0,ix=0,pal=11,m12=1";


/*
/ Plasma Effect
/ adapted from https://github.com/atuline/FastLED-Demos/blob/master/plasma/plasma.ino
*/
void mode_plasma(void) {
  // initialize phases on start
  if (SEGENV.call == 0) {
    SEGENV.aux0 = hw_random8(0,2);  // add a bit of randomness
  }
  unsigned thisPhase = beatsin8_t(6+SEGENV.aux0,-64,64);
  unsigned thatPhase = beatsin8_t(7+SEGENV.aux0,-64,64);

  for (unsigned i = 0; i < SEGLEN; i++) {   // For each of the LED's in the strand, set color &  brightness based on a wave as follows:
    unsigned colorIndex = cubicwave8((i*(2+ 3*(SEGMENT.speed >> 5))+thisPhase) & 0xFF)/2   // factor=23 // Create a wave and add a phase change and add another wave with its own phase change.
                              + cos8_t((i*(1+ 2*(SEGMENT.speed >> 5))+thatPhase) & 0xFF)/2;  // factor=15 // Hey, you can even change the frequencies if you wish.
    unsigned thisBright = qsub8(colorIndex, beatsin8_t(7,0, (128 - (SEGMENT.intensity>>1))));
    SEGMENT.setPixelColor(i, SEGMENT.color_from_palette(colorIndex, false, PALETTE_SOLID_WRAP, 0, thisBright));
  }
}
static const char _data_FX_MODE_PLASMA[] PROGMEM = "Plasma@Phase,!;!;!";


/*
 * Percentage display
 * Intensity values from 0-100 turn on the leds.
 */
void mode_percent(void) {

  unsigned percent = SEGMENT.intensity;
  percent = constrain(percent, 0, 200);
  unsigned active_leds = (percent < 100) ? roundf(SEGLEN * percent / 100.0f)
                                         : roundf(SEGLEN * (200 - percent) / 100.0f);

  unsigned size = (1 + ((SEGMENT.speed * SEGLEN) >> 11));
  if (SEGMENT.speed == 255) size = 255;

  if (percent <= 100) {
    for (unsigned i = 0; i < SEGLEN; i++) {
    	if (i < SEGENV.aux1) {
        if (SEGMENT.check1)
          SEGMENT.setPixelColor(i, SEGMENT.color_from_palette(map(percent,0,100,0,255), false, false, 0));
        else
          SEGMENT.setPixelColor(i, SEGMENT.color_from_palette(i, true, PALETTE_SOLID_WRAP, 0));
    	}
    	else {
        SEGMENT.setPixelColor(i, SEGCOLOR(1));
    	}
    }
  } else {
    for (unsigned i = 0; i < SEGLEN; i++) {
    	if (i < (SEGLEN - SEGENV.aux1)) {
        SEGMENT.setPixelColor(i, SEGCOLOR(1));
    	}
    	else {
        if (SEGMENT.check1)
          SEGMENT.setPixelColor(i, SEGMENT.color_from_palette(map(percent,100,200,255,0), false, false, 0));
        else
          SEGMENT.setPixelColor(i, SEGMENT.color_from_palette(i, true, PALETTE_SOLID_WRAP, 0));
    	}
    }
  }

  if(active_leds > SEGENV.aux1) {  // smooth transition to the target value
    SEGENV.aux1 += size;
    if (SEGENV.aux1 > active_leds) SEGENV.aux1 = active_leds;
  } else if (active_leds < SEGENV.aux1) {
    if (SEGENV.aux1 > size) SEGENV.aux1 -= size; else SEGENV.aux1 = 0;
    if (SEGENV.aux1 < active_leds) SEGENV.aux1 = active_leds;
  }
}
static const char _data_FX_MODE_PERCENT[] PROGMEM = "Percent@!,% of fill,,,,One color;!,!;!";


/*
 * Modulates the brightness similar to a heartbeat
 * (unimplemented?) tries to draw an ECG approximation on a 2D matrix
 */
void mode_heartbeat(void) {
  unsigned bpm = 40 + (SEGMENT.speed >> 3);
  uint32_t msPerBeat = (60000L / bpm);
  uint32_t secondBeat = (msPerBeat / 3);
  uint32_t bri_lower = SEGENV.aux1;
  unsigned long beatTimer = strip.now - SEGENV.step;

  bri_lower = bri_lower * 2042 / (2048 + SEGMENT.intensity);
  SEGENV.aux1 = bri_lower;

  if ((beatTimer > secondBeat) && !SEGENV.aux0) { // time for the second beat?
    SEGENV.aux1 = UINT16_MAX; //3/4 bri
    SEGENV.aux0 = 1;
  }
  if (beatTimer > msPerBeat) { // time to reset the beat timer?
    SEGENV.aux1 = UINT16_MAX; //full bri
    SEGENV.aux0 = 0;
    SEGENV.step = strip.now;
  }

  for (unsigned i = 0; i < SEGLEN; i++) {
    SEGMENT.setPixelColor(i, color_blend(SEGMENT.color_from_palette(i, true, PALETTE_SOLID_WRAP, 0), SEGCOLOR(1), uint8_t(255 - (SEGENV.aux1 >> 8))));
  }
}
static const char _data_FX_MODE_HEARTBEAT[] PROGMEM = "Heartbeat@!,!;!,!;!;01;m12=1";


//  "Pacifica"
//  Gentle, blue-green ocean waves.
//  December 2019, Mark Kriegsman and Mary Corey March.
//  For Dan.
//
//
// In this animation, there are four "layers" of waves of light.
//
// Each layer moves independently, and each is scaled separately.
//
// All four wave layers are added together on top of each other, and then
// another filter is applied that adds "whitecaps" of brightness where the
// waves line up with each other more.  Finally, another pass is taken
// over the led array to 'deepen' (dim) the blues and greens.
//
// The speed and scale and motion each layer varies slowly within independent
// hand-chosen ranges, which is why the code has a lot of low-speed 'beatsin8' functions
// with a lot of oddly specific numeric ranges.
//
// These three custom blue-green color palettes were inspired by the colors found in
// the waters off the southern coast of California, https://goo.gl/maps/QQgd97jjHesHZVxQ7
//
// Modified for WLED, based on https://github.com/FastLED/FastLED/blob/master/examples/Pacifica/Pacifica.ino
//
// Add one layer of waves into the led array
static CRGB pacifica_one_layer(uint16_t i, const CRGBPalette16& p, uint16_t cistart, uint16_t wavescale, uint8_t bri, uint16_t ioff)
{
  unsigned ci = cistart;
  unsigned waveangle = ioff;
  unsigned wavescale_half = (wavescale >> 1) + 20;

  waveangle += ((120 + SEGMENT.intensity) * i); //original 250 * i
  unsigned s16 = sin16_t(waveangle) + 32768;
  unsigned cs = scale16(s16, wavescale_half) + wavescale_half;
  ci += (cs * i);
  unsigned sindex16 = sin16_t(ci) + 32768;
  unsigned sindex8 = scale16(sindex16, 240);
  return CRGB(ColorFromPalette(p, sindex8, bri, LINEARBLEND));
}

void mode_pacifica()
{
  uint32_t nowOld = strip.now;

  CRGBPalette16 pacifica_palette_1 =
    { 0x002229, 0x001E2F, 0x001934, 0x001938, 0x00143F, 0x001443, 0x00B047, 0x00B04C,  // note: palettes are gamma inverted using gamma 2.0 to get closer to pre 16.0 looks
      0x00004F, 0x000054, 0x000062, 0x00006F, 0x00007A, 0x000085, 0x47938A, 0x64D08E };
  CRGBPalette16 pacifica_palette_2 =
    { 0x002229, 0x001E2F, 0x001934, 0x001938, 0x00143F, 0x001443, 0x00B047, 0x00B04C,
      0x00004F, 0x000054, 0x000062, 0x00006F, 0x00007A, 0x000085, 0x369B90, 0x4FDC9B };
  CRGBPalette16 pacifica_palette_3 =
    { 0x00142C, 0x00193B, 0x002247, 0x002551, 0x002C5A, 0x002F63, 0x00346B, 0x003671,
      0x003B78, 0x003F7F, 0x00478E, 0x004D9C, 0x0054A9, 0x005AB4, 0x3F7FDC, 0x5A9CFF };

  if (SEGMENT.palette) {
    pacifica_palette_1 = SEGPALETTE;
    pacifica_palette_2 = SEGPALETTE;
    pacifica_palette_3 = SEGPALETTE;
  }

  // Increment the four "color index start" counters, one for each wave layer.
  // Each is incremented at a different speed, and the speeds vary over time.
  unsigned sCIStart1 = SEGENV.aux0, sCIStart2 = SEGENV.aux1, sCIStart3 = SEGENV.step & 0xFFFF, sCIStart4 = (SEGENV.step >> 16);
  uint32_t deltams = (FRAMETIME >> 2) + ((FRAMETIME * SEGMENT.speed) >> 7);
  uint64_t deltat = (strip.now >> 2) + ((strip.now * SEGMENT.speed) >> 7);
  strip.now = deltat;

  unsigned speedfactor1 = beatsin16_t(3, 179, 269);
  unsigned speedfactor2 = beatsin16_t(4, 179, 269);
  uint32_t deltams1 = (deltams * speedfactor1) / 256;
  uint32_t deltams2 = (deltams * speedfactor2) / 256;
  uint32_t deltams21 = (deltams1 + deltams2) / 2;
  sCIStart1 += (deltams1 * beatsin88_t(1011,10,13));
  sCIStart2 -= (deltams21 * beatsin88_t(777,8,11));
  sCIStart3 -= (deltams1 * beatsin88_t(501,5,7));
  sCIStart4 -= (deltams2 * beatsin88_t(257,4,6));
  SEGENV.aux0 = sCIStart1; SEGENV.aux1 = sCIStart2;
  SEGENV.step = (sCIStart4 << 16) | (sCIStart3 & 0xFFFF);

  // Clear out the LED array to a dim background blue-green
  //SEGMENT.fill(132618);

  unsigned basethreshold = beatsin8_t( 9, 55, 65);
  unsigned wave = beat8( 7 );

  for (unsigned i = 0; i < SEGLEN; i++) {
    CRGB c = CRGB(2, 6, 10);
    // Render each of four layers, with different scales and speeds, that vary over time
    c += pacifica_one_layer(i, pacifica_palette_1, sCIStart1, beatsin16_t(3, 11 * 256, 14 * 256), beatsin8_t(10, 70, 130), 0-beat16(301));
    c += pacifica_one_layer(i, pacifica_palette_2, sCIStart2, beatsin16_t(4,  6 * 256,  9 * 256), beatsin8_t(17, 40,  80),   beat16(401));
    c += pacifica_one_layer(i, pacifica_palette_3, sCIStart3,                         6 * 256 , beatsin8_t(9, 10,38)   , 0-beat16(503));
    c += pacifica_one_layer(i, pacifica_palette_3, sCIStart4,                         5 * 256 , beatsin8_t(8, 10,28)   ,   beat16(601));

    // Add extra 'white' to areas where the four layers of light have lined up brightly
    unsigned threshold = scale8( sin8_t( wave), 20) + basethreshold;
    wave += 7;
    unsigned l = c.getAverageLight();
    if (l > threshold) {
      unsigned overage = l - threshold;
      unsigned overage2 = qadd8(overage, overage);
      c += CRGB(overage, overage2, qadd8(overage2, overage2));
    }

    //deepen the blues and greens  note: no longer needed with proper gamma in 16.0
    //c.blue  = scale8(c.blue,  145);
    //c.green = scale8(c.green, 200);
    //c |= CRGB( 2, 5, 7);

    SEGMENT.setPixelColor(i, c);
  }

  strip.now = nowOld;
}
static const char _data_FX_MODE_PACIFICA[] PROGMEM = "Pacifica@!,Angle;;!;;pal=51";


/*
 * Mode simulates a gradual sunrise
 */
void mode_sunrise() {
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;
  //speed 0 - static sun
  //speed 1 - 60: sunrise time in minutes
  //speed 60 - 120 : sunset time in minutes - 60;
  //speed above: "breathing" rise and set
  if (SEGENV.call == 0 || SEGMENT.speed != SEGENV.aux0) {
    SEGENV.step = millis(); //save starting time, millis() because strip.now can change from sync
    SEGENV.aux0 = SEGMENT.speed;
  }

  SEGMENT.fill(BLACK);
  unsigned stage = 0xFFFF;

  uint32_t s10SinceStart = (millis() - SEGENV.step) /100; //tenths of seconds

  if (SEGMENT.speed > 120) { //quick sunrise and sunset
    unsigned counter = (strip.now >> 1) * (((SEGMENT.speed -120) >> 1) +1);
    stage = triwave16(counter);
  } else if (SEGMENT.speed) { //sunrise
    unsigned durMins = SEGMENT.speed;
    if (durMins > 60) durMins -= 60;
    uint32_t s10Target = durMins * 600;
    if (s10SinceStart > s10Target) s10SinceStart = s10Target;
    stage = map(s10SinceStart, 0, s10Target, 0, 0xFFFF);
    if (SEGMENT.speed > 60) stage = 0xFFFF - stage; //sunset
  }

  for (unsigned i = 0; i <= SEGLEN/2; i++)
  {
    //default palette is Fire    
    unsigned wave = triwave16((i * stage) / SEGLEN);
    wave = (wave >> 8) + ((wave * SEGMENT.intensity) >> 15);
    uint32_t c;
    if (wave > 240) { //clipped, full white sun
      c = SEGMENT.color_from_palette( 240, false, true, 255);
    } else { //transition
      c = SEGMENT.color_from_palette(wave, false, true, 255);
    }
    SEGMENT.setPixelColor(i, c);
    SEGMENT.setPixelColor(SEGLEN - i - 1, c);
  }
}
static const char _data_FX_MODE_SUNRISE[] PROGMEM = "Sunrise@Time [min],Width;;!;;pal=35,sx=60";


/*
 * Effects by Andrew Tuline
 */
static void phased_base(uint8_t moder) {                  // We're making sine waves here. By Andrew Tuline.

  unsigned allfreq = 16;                                          // Base frequency.
  float *phase = reinterpret_cast<float*>(&SEGENV.step);         // Phase change value gets calculated (float fits into unsigned long).
  unsigned cutOff = (255-SEGMENT.intensity);                      // You can change the number of pixels.  AKA INTENSITY (was 192).
  unsigned modVal = 5;//SEGMENT.fft1/8+1;                         // You can change the modulus. AKA FFT1 (was 5).

  unsigned index = strip.now/64;                                  // Set color rotation speed
  *phase += SEGMENT.speed/32.0;                                  // You can change the speed of the wave. AKA SPEED (was .4)

  for (unsigned i = 0; i < SEGLEN; i++) {
    if (moder == 1) modVal = (perlin8(i*10 + i*10) /16);         // Let's randomize our mod length with some Perlin noise.
    unsigned val = (i+1) * allfreq;                              // This sets the frequency of the waves. The +1 makes sure that led 0 is used.
    if (modVal == 0) modVal = 1;
    val += *phase * (i % modVal +1) /2;                          // This sets the varying phase change of the waves. By Andrew Tuline.
    unsigned b = cubicwave8(val);                                 // Now we make an 8 bit sinewave.
    b = (b > cutOff) ? (b - cutOff) : 0;                         // A ternary operator to cutoff the light.
    SEGMENT.setPixelColor(i, color_blend(SEGCOLOR(1), SEGMENT.color_from_palette(index, false, false, 0), uint8_t(b)));
    index += 256 / SEGLEN;
    if (SEGLEN > 256) index ++;                                  // Correction for segments longer than 256 LEDs
  }
}


void mode_phased(void) {
  phased_base(0);
}
static const char _data_FX_MODE_PHASED[] PROGMEM = "Phased@!,!;!,!;!";


void mode_phased_noise(void) {
  phased_base(1);
}
static const char _data_FX_MODE_PHASEDNOISE[] PROGMEM = "Phased Noise@!,!;!,!;!";


void mode_twinkleup(void) {                     // A very short twinkle routine with fade-in and dual controls. By Andrew Tuline.
  unsigned prevSeed = prng.getSeed();           // save seed so we can restore it at the end of the function
  prng.setSeed(535);                            // The randomizer needs to be re-set each time through the loop in order for the same 'random' numbers to be the same each time through.

  for (unsigned i = 0; i < SEGLEN; i++) {
    unsigned ranstart = prng.random8();         // The starting value (aka brightness) for each pixel. Must be consistent each time through the loop for this to work.
    unsigned pixBri = sin8_t(ranstart + 16 * strip.now/(256-SEGMENT.speed));
    if (prng.random8() > SEGMENT.intensity) pixBri = 0;
    SEGMENT.setPixelColor(i, color_blend(SEGCOLOR(1), SEGMENT.color_from_palette(prng.random8()+strip.now/100, false, PALETTE_SOLID_WRAP, 0), pixBri));
  }

  prng.setSeed(prevSeed);                       // restore original seed so other effects can use "random" PRNG
}
static const char _data_FX_MODE_TWINKLEUP[] PROGMEM = "Twinkleup@!,Intensity;!,!;!;;m12=0";


// Peaceful noise that's slow and with gradually changing palettes. Does not support WLED palettes or default colours or controls.
void mode_noisepal(void) {                                    // Slow noise palette by Andrew Tuline.
  unsigned scale = 15 + (SEGMENT.intensity >> 2); //default was 30
  //#define scale 30

  unsigned dataSize = sizeof(CRGBPalette16) * 2; //allocate space for 2 Palettes (2 * 16 * 3 = 96 bytes)
  if (!SEGENV.allocateData(dataSize)) FX_FALLBACK_STATIC; //allocation failed

  CRGBPalette16* palettes = reinterpret_cast<CRGBPalette16*>(SEGENV.data);

  unsigned changePaletteMs = 4000 + SEGMENT.speed *10; //between 4 - 6.5sec
  if (strip.now - SEGENV.step > changePaletteMs)
  {
    SEGENV.step = strip.now;

    unsigned baseI = hw_random8();
    uint32_t minBri = gamma8inv(128); // use gamma inversion on min brightness value to restore pre 16.0 looks (more brilliant palettes)
    palettes[1] = CRGBPalette16(CHSV(baseI+hw_random8(64), 255, hw_random8(minBri,255)), CHSV(baseI+128, 255, hw_random8(minBri,255)), CHSV(baseI+hw_random8(92), 192, hw_random8(minBri,255)), CHSV(baseI+hw_random8(92), 255, hw_random8(minBri,255)));
  }

  //EVERY_N_MILLIS(10) { //(don't have to time this, effect function is only called every 24ms)
  nblendPaletteTowardPalette(palettes[0], palettes[1], 48);               // Blend towards the target palette over 48 iterations.

  if (SEGMENT.palette > 0) palettes[0] = SEGPALETTE;

  for (unsigned i = 0; i < SEGLEN; i++) {
    unsigned index = perlin8(i*scale, SEGENV.aux0+i*scale);                // Get a value from the noise function. I'm using both x and y axis.
    SEGMENT.setPixelColor(i,  ColorFromPalette(palettes[0], index, 255, LINEARBLEND));  // Use my own palette.
  }

  SEGENV.aux0 += beatsin8_t(10,1,4);                                        // Moving along the distance. Vary it a bit with a sine wave.
}
static const char _data_FX_MODE_NOISEPAL[] PROGMEM = "Noise Pal@!,Scale;;!";


// Sine waves that have controllable phase change speed, frequency and cutoff. By Andrew Tuline.
// SEGMENT.speed ->Speed, SEGMENT.intensity -> Frequency (SEGMENT.fft1 -> Color change, SEGMENT.fft2 -> PWM cutoff)
//
void mode_sinewave(void) {             // Adjustable sinewave. By Andrew Tuline
  //#define qsuba(x, b)  ((x>b)?x-b:0)               // Analog Unsigned subtraction macro. if result <0, then => 0

  unsigned colorIndex = strip.now /32;//(256 - SEGMENT.fft1);  // Amount of colour change.

  SEGENV.step += SEGMENT.speed/16;                   // Speed of animation.
  unsigned freq = SEGMENT.intensity/4;//SEGMENT.fft2/8;                       // Frequency of the signal.

  for (unsigned i = 0; i < SEGLEN; i++) {                 // For each of the LED's in the strand, set a brightness based on a wave as follows:
    uint8_t pixBri = cubicwave8((i*freq)+SEGENV.step);//qsuba(cubicwave8((i*freq)+SEGENV.step), (255-SEGMENT.intensity)); // qsub sets a minimum value called thiscutoff. If < thiscutoff, then bright = 0. Otherwise, bright = 128 (as defined in qsub)..
    //setPixCol(i, i*colorIndex/255, pixBri);
    SEGMENT.setPixelColor(i, color_blend(SEGCOLOR(1), SEGMENT.color_from_palette(i*colorIndex/255, false, PALETTE_SOLID_WRAP, 0), pixBri));
  }
}
static const char _data_FX_MODE_SINEWAVE[] PROGMEM = "Sine@!,Scale;;!";


/*
 * Best of both worlds from Palette and Spot effects. By Aircoookie
 */
void mode_flow(void)
{
  unsigned counter = 0;
  if (SEGMENT.speed != 0)
  {
    counter = strip.now * ((SEGMENT.speed >> 2) +1);
    counter = counter >> 8;
  }

  unsigned maxZones = SEGLEN / 6; //only looks good if each zone has at least 6 LEDs
  int zones = (SEGMENT.intensity * maxZones) >> 8;
  if (zones & 0x01) zones++; //zones must be even
  if (zones < 2) zones = 2;
  int zoneLen = SEGLEN / zones;
  int requiredZones = (SEGLEN + zoneLen - 1) / zoneLen;
  zones = requiredZones + 2; //add extra zones to cover beginning and end of segment (compensate integer truncation)
  int offset = ((int)SEGLEN - (zones * zoneLen)) / 2; // center the zones on the segment (can not use bit shift on negative number)

  for (int z = 0; z < zones; z++)
  {
    int pos = offset + z * zoneLen;
    for (int i = 0; i < zoneLen; i++)
    {
      unsigned colorIndex = (i * 255 / zoneLen) - counter;
      int led = (z & 0x01) ? i : (zoneLen -1) -i;
      if (SEGMENT.reverse) led = (zoneLen -1) -led;
      SEGMENT.setPixelColor(pos + led, SEGMENT.color_from_palette(colorIndex, false, true, 255));
    }
  }
}
static const char _data_FX_MODE_FLOW[] PROGMEM = "Flow@!,Zones;;!;;m12=1"; //vertical


/*
 * Dots waving around in a sine/pendulum motion.
 * Little pixel birds flying in a circle. By Aircoookie
 */
void mode_chunchun(void)
{
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;
  SEGMENT.fade_out(254); // add a bit of trail
  unsigned counter = strip.now * (6 + (SEGMENT.speed >> 4));
  unsigned numBirds = 2 + (SEGLEN >> 3);  // 2 + 1/8 of a segment
  unsigned span = (SEGMENT.intensity << 8) / numBirds;

  for (unsigned i = 0; i < numBirds; i++)
  {
    counter -= span;
    unsigned megumin = sin16_t(counter) + 0x8000;
    unsigned bird = uint32_t(megumin * SEGLEN) >> 16;
    bird = constrain(bird, 0U, SEGLEN-1U);
    SEGMENT.setPixelColor(bird, SEGMENT.color_from_palette((i * 255)/ numBirds, false, false, 0)); // no palette wrapping
  }
}
static const char _data_FX_MODE_CHUNCHUN[] PROGMEM = "Chunchun@!,Gap size;!,!;!";

#define SPOT_TYPE_SOLID       0
#define SPOT_TYPE_GRADIENT    1
#define SPOT_TYPE_2X_GRADIENT 2
#define SPOT_TYPE_2X_DOT      3
#define SPOT_TYPE_3X_DOT      4
#define SPOT_TYPE_4X_DOT      5
#define SPOT_TYPES_COUNT      6
#ifdef ESP8266
  #define SPOT_MAX_COUNT 17          //Number of simultaneous waves
#else
  #define SPOT_MAX_COUNT 49          //Number of simultaneous waves
#endif

#ifdef WLED_PS_DONT_REPLACE_1D_FX
//13 bytes
typedef struct Spotlight {
  float speed;
  uint8_t colorIdx;
  int16_t position;
  unsigned long lastUpdateTime;
  uint8_t width;
  uint8_t type;
} spotlight;

/*
 * Spotlights moving back and forth that cast dancing shadows.
 * Shine this through tree branches/leaves or other close-up objects that cast
 * interesting shadows onto a ceiling or tarp.
 *
 * By Steve Pomeroy @xxv
 */
void mode_dancing_shadows(void)
{
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;
  unsigned numSpotlights = map(SEGMENT.intensity, 0, 255, 2, SPOT_MAX_COUNT);  // 49 on 32 segment ESP32, 17 on 16 segment ESP8266
  bool initialize = SEGENV.aux0 != numSpotlights;
  SEGENV.aux0 = numSpotlights;

  unsigned dataSize = sizeof(spotlight) * numSpotlights;
  if (!SEGENV.allocateData(dataSize)) FX_FALLBACK_STATIC; //allocation failed
  Spotlight* spotlights = reinterpret_cast<Spotlight*>(SEGENV.data);

  SEGMENT.fill(BLACK);

  unsigned long time = strip.now;
  bool respawn = false;

  for (size_t i = 0; i < numSpotlights; i++) {
    if (!initialize) {
      // advance the position of the spotlight
      int delta = (float)(time - spotlights[i].lastUpdateTime) *
                  (spotlights[i].speed * ((1.0 + SEGMENT.speed)/100.0));

      if (abs(delta) >= 1) {
        spotlights[i].position += delta;
        spotlights[i].lastUpdateTime = time;
      }

      respawn = (spotlights[i].speed > 0.0 && spotlights[i].position > (int)(SEGLEN + 2))
             || (spotlights[i].speed < 0.0 && spotlights[i].position < -(spotlights[i].width + 2));
    }

    if (initialize || respawn) {
      spotlights[i].colorIdx = hw_random8();
      spotlights[i].width = hw_random8(1, 10);

      spotlights[i].speed = 1.0/hw_random8(4, 50);

      if (initialize) {
        spotlights[i].position = hw_random16(SEGLEN);
        spotlights[i].speed *= hw_random8(2) ? 1.0 : -1.0;
      } else {
        if (hw_random8(2)) {
          spotlights[i].position = SEGLEN + spotlights[i].width;
          spotlights[i].speed *= -1.0;
        }else {
          spotlights[i].position = -spotlights[i].width;
        }
      }

      spotlights[i].lastUpdateTime = time;
      spotlights[i].type = hw_random8(SPOT_TYPES_COUNT);
    }

    uint32_t color = SEGMENT.color_from_palette(spotlights[i].colorIdx, false, false, 255);
    int start = spotlights[i].position;

    if (spotlights[i].width <= 1) {
      if (start >= 0 && start < (int)SEGLEN) {
        SEGMENT.blendPixelColor(start, color, 128);
      }
    } else {
      switch (spotlights[i].type) {
        case SPOT_TYPE_SOLID:
          for (size_t j = 0; j < spotlights[i].width; j++) {
            if ((start + j) >= 0 && (start + j) < SEGLEN) {
              SEGMENT.blendPixelColor(start + j, color, 128);
            }
          }
        break;

        case SPOT_TYPE_GRADIENT:
          for (size_t j = 0; j < spotlights[i].width; j++) {
            if ((start + j) >= 0 && (start + j) < SEGLEN) {
              SEGMENT.blendPixelColor(start + j, color, cubicwave8(map(j, 0, spotlights[i].width - 1, 0, 255)));
            }
          }
        break;

        case SPOT_TYPE_2X_GRADIENT:
          for (size_t j = 0; j < spotlights[i].width; j++) {
            if ((start + j) >= 0 && (start + j) < SEGLEN) {
              SEGMENT.blendPixelColor(start + j, color, cubicwave8(2 * map(j, 0, spotlights[i].width - 1, 0, 255)));
            }
          }
        break;

        case SPOT_TYPE_2X_DOT:
          for (size_t j = 0; j < spotlights[i].width; j += 2) {
            if ((start + j) >= 0 && (start + j) < SEGLEN) {
              SEGMENT.blendPixelColor(start + j, color, 128);
            }
          }
        break;

        case SPOT_TYPE_3X_DOT:
          for (size_t j = 0; j < spotlights[i].width; j += 3) {
            if ((start + j) >= 0 && (start + j) < SEGLEN) {
              SEGMENT.blendPixelColor(start + j, color, 128);
            }
          }
        break;

        case SPOT_TYPE_4X_DOT:
          for (size_t j = 0; j < spotlights[i].width; j += 4) {
            if ((start + j) >= 0 && (start + j) < SEGLEN) {
              SEGMENT.blendPixelColor(start + j, color, 128);
            }
          }
        break;
      }
    }
  }
}
static const char _data_FX_MODE_DANCING_SHADOWS[] PROGMEM = "Dancing Shadows@!,# of shadows;!;!";
#endif // WLED_PS_DONT_REPLACE_1D_FX

/*
  Imitates a washing machine, rotating same waves forward, then pause, then backward.
  By Stefan Seegel
*/
void mode_washing_machine(void) {
  int speed = tristate_square8(strip.now >> 7, 90, 15);

  SEGENV.step += (speed * 2048) / (512 - SEGMENT.speed);

  for (unsigned i = 0; i < SEGLEN; i++) {
    uint8_t col = sin8_t(((SEGMENT.intensity / 25 + 1) * 255 * i / SEGLEN) + (SEGENV.step >> 7));
    SEGMENT.setPixelColor(i, SEGMENT.color_from_palette(col, false, PALETTE_SOLID_WRAP, 3));
  }
}
static const char _data_FX_MODE_WASHING_MACHINE[] PROGMEM = "Washing Machine@!,!;;!";


/*
  Image effect
  Draws a .gif image from filesystem on the matrix/strip
*/
void mode_image(void) {
  #ifndef WLED_ENABLE_GIF
  FX_FALLBACK_STATIC;
  #else
  renderImageToSegment(SEGMENT);
  #endif
  // if (status != 0 && status != 254 && status != 255) {
  //   Serial.print("GIF renderer return: ");
  //   Serial.println(status);
  // }
}
static const char _data_FX_MODE_IMAGE[] PROGMEM = "Image@!,Blur,;;;12;sx=128,ix=0";

/*
  Blends random colors across palette
  Modified, originally by Mark Kriegsman https://gist.github.com/kriegsman/1f7ccbbfa492a73c015e
*/
void mode_blends(void) {
  unsigned pixelLen = SEGLEN > UINT8_MAX ? UINT8_MAX : SEGLEN;
  unsigned dataSize = sizeof(uint32_t) * (pixelLen + 1);  // max segment length of 56 pixels on 16 segment ESP8266
  if (!SEGENV.allocateData(dataSize)) FX_FALLBACK_STATIC; //allocation failed
  uint32_t* pixels = reinterpret_cast<uint32_t*>(SEGENV.data);
  uint8_t blendSpeed = map(SEGMENT.intensity, 0, UINT8_MAX, 10, 128);
  unsigned shift = (strip.now * ((SEGMENT.speed >> 3) +1)) >> 8;

  for (unsigned i = 0; i < pixelLen; i++) {
    pixels[i] = color_blend(pixels[i], SEGMENT.color_from_palette(shift + quadwave8((i + 1) * 16), false, PALETTE_SOLID_WRAP, 255), blendSpeed);
    shift += 3;
  }

  unsigned offset = 0;
  for (unsigned i = 0; i < SEGLEN; i++) {
    SEGMENT.setPixelColor(i, pixels[offset++]);
    if (offset >= pixelLen) offset = 0;
  }
}
static const char _data_FX_MODE_BLENDS[] PROGMEM = "Blends@Shift speed,Blend speed;;!";


/*
  TV Simulator
  Modified and adapted to WLED by Def3nder, based on "Fake TV Light for Engineers" by Phillip Burgess https://learn.adafruit.com/fake-tv-light-for-engineers/arduino-sketch
*/
//43 bytes
typedef struct TvSim {
  uint32_t totalTime = 0;
  uint32_t fadeTime  = 0;
  uint32_t startTime = 0;
  uint32_t elapsed   = 0;
  uint32_t pixelNum  = 0;
  uint16_t sliderValues = 0;
  uint32_t sceeneStart    = 0;
  uint32_t sceeneDuration = 0;
  uint16_t sceeneColorHue = 0;
  uint8_t  sceeneColorSat = 0;
  uint8_t  sceeneColorBri = 0;
  uint8_t  actualColorR = 0;
  uint8_t  actualColorG = 0;
  uint8_t  actualColorB = 0;
  uint16_t pr = 0; // Prev R, G, B
  uint16_t pg = 0;
  uint16_t pb = 0;
} tvSim;

void mode_tv_simulator(void) {
  int nr, ng, nb, r, g, b, i, hue;
  uint8_t  sat, bri, j;

  if (!SEGENV.allocateData(sizeof(tvSim))) FX_FALLBACK_STATIC; //allocation failed
  TvSim* tvSimulator = reinterpret_cast<TvSim*>(SEGENV.data);

  uint8_t colorSpeed     = map(SEGMENT.speed,     0, UINT8_MAX,  1, 20);
  uint8_t colorIntensity = map(SEGMENT.intensity, 0, UINT8_MAX, 10, 30);

  i = SEGMENT.speed << 8 | SEGMENT.intensity;
  if (i != tvSimulator->sliderValues) {
    tvSimulator->sliderValues = i;
    SEGENV.aux1 = 0;
  }

    // create a new sceene
    if (((strip.now - tvSimulator->sceeneStart) >= tvSimulator->sceeneDuration) || SEGENV.aux1 == 0) {
      tvSimulator->sceeneStart    = strip.now;                                               // remember the start of the new sceene
      tvSimulator->sceeneDuration = hw_random16(60* 250* colorSpeed, 60* 750 * colorSpeed);    // duration of a "movie sceene" which has similar colors (5 to 15 minutes with max speed slider)
      tvSimulator->sceeneColorHue = hw_random16(   0, 768);                                    // random start color-tone for the sceene
      tvSimulator->sceeneColorSat = hw_random8 ( 100, 130 + colorIntensity);                   // random start color-saturation for the sceene
      tvSimulator->sceeneColorBri = hw_random8 ( 200, 240);                                    // random start color-brightness for the sceene
      SEGENV.aux1 = 1;
      SEGENV.aux0 = 0;
    }

    // slightly change the color-tone in this sceene
    if (SEGENV.aux0 == 0) {
      // hue change in both directions
      j = hw_random8(4 * colorIntensity);
      hue = (hw_random8() < 128) ? ((j < tvSimulator->sceeneColorHue)       ? tvSimulator->sceeneColorHue - j : 767 - tvSimulator->sceeneColorHue - j) :  // negative
                                ((j + tvSimulator->sceeneColorHue) < 767 ? tvSimulator->sceeneColorHue + j : tvSimulator->sceeneColorHue + j - 767) ;  // positive

      // saturation
      j = hw_random8(2 * colorIntensity);
      sat = (tvSimulator->sceeneColorSat - j) < 0 ? 0 : tvSimulator->sceeneColorSat - j;

      // brightness
      j = hw_random8(100);
      bri = (tvSimulator->sceeneColorBri - j) < 0 ? 0 : tvSimulator->sceeneColorBri - j;

      // calculate R,G,B from HSV
      // Source: https://blog.adafruit.com/2012/03/14/constant-brightness-hsb-to-rgb-algorithm/
      { // just to create a local scope for  the variables
        uint8_t temp[5], n = (hue >> 8) % 3;
        uint8_t x = ((((hue & 255) * sat) >> 8) * bri) >> 8;
        uint8_t s = (  (256 - sat) * bri) >> 8;
        temp[0] = temp[3] =       s;
        temp[1] = temp[4] =   x + s;
        temp[2] =           bri - x;
        tvSimulator->actualColorR = temp[n + 2];
        tvSimulator->actualColorG = temp[n + 1];
        tvSimulator->actualColorB = temp[n    ];
      }
    }
    // expand to 16 bit
    nr = (uint8_t)(tvSimulator->actualColorR) * 257; // New R/G/B
    ng = (uint8_t)(tvSimulator->actualColorG) * 257;
    nb = (uint8_t)(tvSimulator->actualColorB) * 257;

  if (SEGENV.aux0 == 0) {  // initialize next iteration
    SEGENV.aux0 = 1;

    // randomize total duration and fade duration for the actual color
    tvSimulator->totalTime = hw_random16(250, 2500);                   // Semi-random pixel-to-pixel time
    tvSimulator->fadeTime  = hw_random16(0, tvSimulator->totalTime);   // Pixel-to-pixel transition time
    if (hw_random8(10) < 3) tvSimulator->fadeTime = 0;                 // Force scene cut 30% of time

    tvSimulator->startTime = strip.now;
  } // end of initialization

  // how much time is elapsed ?
  tvSimulator->elapsed = strip.now - tvSimulator->startTime;

  // fade from prev color to next color
  if (tvSimulator->elapsed < tvSimulator->fadeTime) {
    r = map(tvSimulator->elapsed, 0, tvSimulator->fadeTime, tvSimulator->pr, nr);
    g = map(tvSimulator->elapsed, 0, tvSimulator->fadeTime, tvSimulator->pg, ng);
    b = map(tvSimulator->elapsed, 0, tvSimulator->fadeTime, tvSimulator->pb, nb);
  } else { // Avoid divide-by-zero in map()
    r = nr;
    g = ng;
    b = nb;
  }

  // set strip color
  for (i = 0; i < (int)SEGLEN; i++) {
    SEGMENT.setPixelColor(i, r >> 8, g >> 8, b >> 8);  // Quantize to 8-bit
  }

  // if total duration has passed, remember last color and restart the loop
  if ( tvSimulator->elapsed >= tvSimulator->totalTime) {
    tvSimulator->pr = nr; // Prev RGB = new RGB
    tvSimulator->pg = ng;
    tvSimulator->pb = nb;
    SEGENV.aux0 = 0;
  }
}
static const char _data_FX_MODE_TV_SIMULATOR[] PROGMEM = "TV Simulator@!,!;;!;01";


/*
  Aurora effect by @Mazen
  improved and converted to integer math by @dedehai
*/

//CONFIG
#ifdef ESP8266
  #define W_MAX_COUNT  9          //Number of simultaneous waves
#else
  #define W_MAX_COUNT 20          //Number of simultaneous waves
#endif
#define W_MAX_SPEED 6             //Higher number, higher speed
#define W_WIDTH_FACTOR 6          //Higher number, smaller waves

// fixed-point math scaling
#define AW_SHIFT 16
#define AW_SCALE (1 << AW_SHIFT)  // 65536 representing 1.0

// 32 bytes
class AuroraWave {
  private:
    int32_t center;               // scaled by AW_SCALE
    uint32_t ageFactor_cached;    // cached age factor scaled by AW_SCALE
    uint16_t ttl;
    uint16_t age;
    uint16_t width;
    uint16_t basealpha;           // scaled by AW_SCALE
    uint16_t speed_factor;        // scaled by AW_SCALE
    int16_t  wave_start;          // wave start LED index
    int16_t  wave_end;            // wave end LED index
    bool goingleft;
    bool alive = true;
    CRGBW basecolor;

  public:
    void init(uint32_t segment_length, CRGBW color) {
      ttl = hw_random16(500, 1501);
      basecolor = color;
      basealpha = hw_random8(60, 100) * AW_SCALE / 100; // 0-99% note: if using 100% there is risk of integer overflow
      age = 0;
      width = hw_random16(segment_length / 20, segment_length / W_WIDTH_FACTOR) + 1;
      center = (((uint32_t)hw_random8(101) << AW_SHIFT) / 100) * segment_length; // 0-100%
      goingleft = hw_random8() & 0x01; // 50/50 chance
      speed_factor = (((uint32_t)hw_random8(10, 31) * W_MAX_SPEED) << AW_SHIFT) / (100 * 255);
      alive = true;
    }

    void updateCachedValues() {
      uint32_t half_ttl = ttl >> 1;
      if (age < half_ttl) {
        ageFactor_cached = ((uint32_t)age << AW_SHIFT) / half_ttl;
      } else {
        ageFactor_cached = ((uint32_t)(ttl - age) << AW_SHIFT) / half_ttl;
      }
      if (ageFactor_cached >= AW_SCALE) ageFactor_cached = AW_SCALE - 1; // prevent overflow

      uint32_t center_led = center >> AW_SHIFT;
      wave_start = (int16_t)center_led - (int16_t)width;
      wave_end = (int16_t)center_led + (int16_t)width;
    }

    CRGBW getColorForLED(int ledIndex) {
      // linear brightness falloff from center to edge of wave
      if (ledIndex < wave_start || ledIndex > wave_end) return 0;
      int32_t ledIndex_scaled = (int32_t)ledIndex << AW_SHIFT;
      int32_t offset = ledIndex_scaled - center;
      if (offset < 0) offset = -offset;
      uint32_t offsetFactor = offset / width;  // scaled by AW_SCALE
      if (offsetFactor > AW_SCALE) return 0;   // outside of wave
      uint32_t brightness_factor = (AW_SCALE - offsetFactor);
      brightness_factor = (brightness_factor * ageFactor_cached) >> AW_SHIFT;
      brightness_factor = (brightness_factor * basealpha) >> AW_SHIFT;

      CRGBW rgb;
      rgb.r = (basecolor.r * brightness_factor) >> AW_SHIFT;
      rgb.g = (basecolor.g * brightness_factor) >> AW_SHIFT;
      rgb.b = (basecolor.b * brightness_factor) >> AW_SHIFT;
      rgb.w = (basecolor.w * brightness_factor) >> AW_SHIFT;

      return rgb;
    };

    //Change position and age of wave
    //Determine if its still "alive"
    void update(uint32_t segment_length, uint32_t speed) {
      int32_t step = speed_factor * speed;
      center += goingleft ? -step : step;
      age++;

      if (age > ttl) {
        alive = false;
      } else {
        uint32_t width_scaled = (uint32_t)width << AW_SHIFT;
        uint32_t segment_length_scaled = segment_length << AW_SHIFT;

         if (goingleft) {
           if (center < - (int32_t)width_scaled) {
             alive = false;
           }
         } else {
           if (center > (int32_t)segment_length_scaled + (int32_t)width_scaled) {
             alive = false;
           }
         }
      }
    };

    bool stillAlive() { return alive; }
};

void mode_aurora(void) {
  AuroraWave* waves;
  SEGENV.aux1 = map(SEGMENT.intensity, 0, 255, 2, W_MAX_COUNT); // aux1 = Wavecount
  if (!SEGENV.allocateData(sizeof(AuroraWave) * SEGENV.aux1)) {
    FX_FALLBACK_STATIC;
  }
  waves = reinterpret_cast<AuroraWave*>(SEGENV.data);

  // note: on first call, SEGENV.data is zero -> all waves are dead and will be initialized
  for (int i = 0; i < SEGENV.aux1; i++) {
    waves[i].update(SEGLEN, SEGMENT.speed);
    if (!(waves[i].stillAlive())) {
      waves[i].init(SEGLEN, SEGMENT.color_from_palette(hw_random8(), false, false, hw_random8(0, 3)));
    }
    waves[i].updateCachedValues();
  }

  uint8_t backlight = 0; // note: original code used 1, with inverse gamma applied background would never be black
  if (SEGCOLOR(0)) backlight++;
  if (SEGCOLOR(1)) backlight++;
  if (SEGCOLOR(2)) backlight++;
  backlight = gamma8inv(backlight); // preserve backlight when using gamma correction

  for (unsigned i = 0; i < SEGLEN; i++) {
    CRGBW mixedRgb = CRGBW(backlight, backlight, backlight);

    for (int j = 0; j < SEGENV.aux1; j++) {
      CRGBW rgb = waves[j].getColorForLED(i);
      mixedRgb = color_add(mixedRgb, rgb); // sum all waves influencing this pixel
    }

    SEGMENT.setPixelColor(i, mixedRgb);
  }
}
static const char _data_FX_MODE_AURORA[] PROGMEM = "Aurora@!,!;1,2,3;!;;sx=24,pal=50";


/** Softly floating colorful clouds.
 * This is a very smooth effect that moves colorful clouds randomly around the LED strip.
 * It was initially intended for rather unobtrusive ambient lights (with very slow speed settings).
 * Nevertheless, it appears completely different and quite vibrant when the sliders are moved near
 * to their limits. No matter in which direction or in which combination...
 * Ported to WLED from https://github.com/JoaDick/EyeCandy/blob/master/ColorClouds.h
 */
void mode_ColorClouds()
{
  // Set random start points for clouds and color.
  if (SEGENV.call == 0) {
    SEGENV.aux0 = hw_random16();
    SEGENV.aux1 = hw_random16();
  }
  const uint32_t volX0 = SEGENV.aux0;
  const uint32_t hueX0 = SEGENV.aux1;
  const uint8_t hueOffset0 = volX0 + hueX0; // derive a 3rd random number

  // Makes a very soft wraparound of the color palette by putting more emphasis on the begin & end
  // of the palette (or on the red'ish colors in case of a rainbow spectrum).
  // This gives the effect oftentimes an even more calm perception.
  const bool cozy = SEGMENT.check3;

  // Higher values make the clouds move faster.
  const uint32_t volSpeed = 1 + SEGMENT.speed;
  
  // Higher values make the color change faster.
  const uint32_t hueSpeed = 1 + SEGMENT.intensity;
  
  // Higher values make more clouds (but smaller ones).
  const uint32_t volSqueeze = 8 + SEGMENT.custom1;
  
  // Higher values make the clouds more colorful.
  const uint32_t hueSqueeze = SEGMENT.custom2;

  // Higher values make larger gaps between the clouds.
  const int32_t volCutoff   = 12500 + SEGMENT.custom3 * 900;
  const int32_t volSaturate = 52000;
  // Note: When adjusting these calculations, ensure that volCutoff is always smaller than volSaturate.

  const uint32_t now = strip.now;
  const uint32_t volT = now * volSpeed / 8;
  const uint32_t hueT = now * hueSpeed / 8;
  const uint8_t hueOffset = beat88(64) >> 8;

  for (int i = 0; i < SEGLEN; i++) {
    const uint32_t volX = i * volSqueeze * 64;
    int32_t vol = perlin16(volX0 + volX, volT);
    vol = map(vol, volCutoff, volSaturate, 0, 255);
    vol = constrain(vol, 0, 255);

    const uint32_t hueX = i * hueSqueeze * 8;
    uint8_t hue = perlin16(hueX0 + hueX, hueT) >> 7;
    hue += hueOffset0;
    hue += hueOffset;
    if (cozy) {
      hue = cos8_t(128 + hue / 2);
    }

    uint32_t pixel;
    if (SEGMENT.palette) { pixel = SEGMENT.color_from_palette(hue, false, true, 0, vol); }
    else { pixel = CRGBW(CHSV32(hue, 255, vol)); }

    // Suppress extremely dark pixels to avoid flickering of plain r/g/b.
    if (int(R(pixel)) + G(pixel) + B(pixel) <= 2) {
      pixel = 0;
    }

    SEGMENT.setPixelColor(i, pixel);
  }
}
static const char _data_FX_MODE_COLORCLOUDS[] PROGMEM = "Color Clouds@!,!,Clouds,Colors,Distance,,,Cozy;;!;;sx=24,ix=32,c1=48,c2=64,c3=12,pal=0";


// WLED-SR effects

/////////////////////////
//     Perlin Move     //
/////////////////////////
// 16 bit perlinmove. Use Perlin Noise instead of sinewaves for movement. By Andrew Tuline.
// Controls are speed, # of pixels, faderate.
void mode_perlinmove(void) {
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;
  SEGMENT.fade_out(255-SEGMENT.custom1);
  for (int i = 0; i < SEGMENT.intensity/16 + 1; i++) {
    unsigned locn = perlin16(strip.now*128/(260-SEGMENT.speed)+i*15000, strip.now*128/(260-SEGMENT.speed)); // Get a new pixel location from moving noise.
    unsigned pixloc = map(locn, 50*256, 192*256, 0, SEGLEN-1);                                            // Map that to the length of the strand, and ensure we don't go over.
    SEGMENT.setPixelColor(pixloc, SEGMENT.color_from_palette(pixloc%255, false, PALETTE_SOLID_WRAP, 0));
  }
} // mode_perlinmove()
static const char _data_FX_MODE_PERLINMOVE[] PROGMEM = "Perlin Move@!,# of pixels,Fade rate;!,!;!";


/////////////////////////
//     Waveins         //
/////////////////////////
// Uses beatsin8() + phase shifting. By: Andrew Tuline
void mode_wavesins(void) {

  for (unsigned i = 0; i < SEGLEN; i++) {
    uint8_t bri = sin8_t(strip.now/4 + i * SEGMENT.intensity);
    uint8_t index = beatsin8_t(SEGMENT.speed, SEGMENT.custom1, SEGMENT.custom1+SEGMENT.custom2, 0, i * (SEGMENT.custom3<<3)); // custom3 is reduced resolution slider
    //SEGMENT.setPixelColor(i, ColorFromPalette(SEGPALETTE, index, bri, LINEARBLEND));
    SEGMENT.setPixelColor(i, SEGMENT.color_from_palette(index, false, PALETTE_SOLID_WRAP, 0, bri));
  }
} // mode_waveins()
static const char _data_FX_MODE_WAVESINS[] PROGMEM = "Wavesins@!,Brightness variation,Starting color,Range of colors,Color variation;!;!";


//////////////////////////////
//     Flow Stripe          //
//////////////////////////////
// By: ldirko  https://editor.soulmatelights.com/gallery/392-flow-led-stripe , modifed by: Andrew Tuline, fixed by @DedeHai
void mode_FlowStripe(void) {
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;
  const int hl = SEGLEN * 10 / 13;
  uint8_t hue = strip.now / (SEGMENT.speed+1);
  uint32_t t = strip.now / (SEGMENT.intensity/8+1);

  for (unsigned i = 0; i < SEGLEN; i++) {
    int c = ((abs((int)i - hl) * 127) / hl);
    c = sin8_t(c);
    c = sin8_t(c / 2 + t);
    byte b = sin8_t(c + t/8);
    SEGMENT.setPixelColor(i, SEGMENT.color_from_palette(b + hue, false, true, 3));
  }
} // mode_FlowStripe()
static const char _data_FX_MODE_FLOWSTRIPE[] PROGMEM = "Flow Stripe@Hue speed,Effect speed;;!;pal=11";

/*
  Shimmer effect: moves a gradient with optional modulators across the strip at a given interval, up to 60 seconds
  It can be used as an overlay to other effects or standalone
  by DedeHai (Damian Schneider), based on idea from @Charming-Lime (#4905)
*/
void mode_shimmer() {
  if(!SEGENV.allocateData(sizeof(uint32_t))) { FX_FALLBACK_STATIC; }
  uint32_t* lastTime = reinterpret_cast<uint32_t*>(SEGENV.data);

  uint32_t radius = (SEGMENT.custom1 * SEGLEN >> 7) + 1;        // [1, 2*SEGLEN+1] pixels
  uint32_t traversalDistance = (SEGLEN + 2 * radius) << 8;      // total subpixels to cross, 1 pixel = 256 subpixels
  uint32_t traversalTime = 200 + (255 - SEGMENT.speed) * 80;    // [200, 20600] ms
  uint32_t speed = ((traversalDistance << 5) / traversalTime);  // subpixels/512ms
  int32_t  position = static_cast<int32_t>(SEGENV.step);        // current position in subpixels
  uint16_t inputstate = (uint16_t(SEGMENT.intensity) << 8) | uint16_t(SEGMENT.custom1); // current user input state

  // init
  if (SEGENV.call == 0 || inputstate != SEGENV.aux1) {
    position = -(radius << 8);
    SEGENV.aux0 = 0; // aux0 is pause timer
    *lastTime = strip.now;
    SEGENV.aux1 = inputstate; // save user input state
  }

  if(SEGMENT.speed) {
    uint32_t deltaTime = (strip.now - *lastTime) & 0x7F; // clamp to 127ms to avoid overflows. note: speed*deltaTime can still overflow for segments > ~10k pixels
    *lastTime = strip.now;

    if (SEGENV.aux0 > 0) {
      SEGENV.aux0 = (SEGENV.aux0 > deltaTime) ? SEGENV.aux0 - deltaTime : 0;
    } else {
      // calculate movement step and update position
      int32_t step = 1 + ((speed * deltaTime) >> 5); // subpixels moved this frame. note >>5 as speed is in subpixels/512ms
      position += step;
      int endposition = (SEGLEN + radius) << 8;
      if (position > endposition) {
        SEGENV.aux0 = SEGMENT.intensity * 236; // [0, 60180] ms pause
        if(SEGMENT.check3) SEGENV.aux0 = hw_random(SEGENV.aux0 + 1000); // randomise interval, +1 second to affect low intensity values
        position = -(radius << 8); // reset to start position (out of frame)
      }
      SEGENV.step = (uint32_t)position; // save back
    }

    if (SEGMENT.check2)
      position = (SEGLEN << 8) - position;   // invert position (and direction)
  } else {
    position = (SEGLEN << 7); // at speed=0, make it static in the center (this enables to use modulators only)
  }

  for (int i = 0; i < SEGLEN; i++) {
    uint32_t dist = abs(position - (i << 8));
    if (dist < (radius << 8)) {
      uint32_t color = SEGMENT.color_from_palette(i * 255 / SEGLEN, false, false, 0);
      uint8_t blend = dist / radius; // linear gradient note: dist is in subpixels, radius in pixels, result is [0, 255] since dist < radius*256
      if (SEGMENT.custom2) {
        uint8_t modVal; // modulation value
        if (SEGMENT.check1) {
          modVal = (sin16_t((i * SEGMENT.custom2 << 6) + (strip.now * SEGMENT.custom3 << 5)) >> 8) + 128; // sine modulation: regular "Zebra" stripes
        } else {
          modVal = perlin16((i * SEGMENT.custom2 << 7), strip.now * SEGMENT.custom3 << 5) >> 8; // perlin noise modulation
        }
        color = color_fade(color, modVal, true); // dim by modulator value
      }
      SEGMENT.setPixelColor(i, color_blend(color, SEGCOLOR(1), blend)); // blend to background color
    } else {
      SEGMENT.setPixelColor(i, SEGCOLOR(1));
    }
  }
}
static const char _data_FX_MODE_SHIMMER[] PROGMEM = "Shimmer@Speed,Interval,Size,Granular,Flow,Zebra,Reverse,Sporadic;Fx,Bg,Cx;!;1;pal=15,sx=220,ix=10,c2=0,c3=0";

#ifndef WLED_DISABLE_2D
///////////////////////////////////////////////////////////////////////////////
//***************************  2D routines  ***********************************


// Black hole
void mode_2DBlackHole(void) {            // By: Stepko https://editor.soulmatelights.com/gallery/1012 , Modified by: Andrew Tuline
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;
  int x, y;

  SEGMENT.fadeToBlackBy(16 + (SEGMENT.speed>>3)); // create fading trails
  unsigned long t = strip.now/128;                 // timebase
  // outer stars
  for (size_t i = 0; i < 8; i++) {
    x = beatsin8_t(SEGMENT.custom1>>3,   0, cols - 1, 0, ((i % 2) ? 128 : 0) + t * i);
    y = beatsin8_t(SEGMENT.intensity>>3, 0, rows - 1, 0, ((i % 2) ? 192 : 64) + t * i);
    SEGMENT.addPixelColorXY(x, y, SEGMENT.color_from_palette(i*32, false, PALETTE_SOLID_WRAP, SEGMENT.check1?0:255));
  }
  // inner stars
  for (size_t i = 0; i < 4; i++) {
    x = beatsin8_t(SEGMENT.custom2>>3, cols/4, cols - 1 - cols/4, 0, ((i % 2) ? 128 : 0) + t * i);
    y = beatsin8_t(SEGMENT.custom3   , rows/4, rows - 1 - rows/4, 0, ((i % 2) ? 192 : 64) + t * i);
    SEGMENT.addPixelColorXY(x, y, SEGMENT.color_from_palette(255-i*64, false, PALETTE_SOLID_WRAP, SEGMENT.check1?0:255));
  }
  // central white dot
  SEGMENT.setPixelColorXY(cols/2, rows/2, WHITE);
  // blur everything a bit
  if (SEGMENT.check3) SEGMENT.blur(16, cols*rows < 100);
} // mode_2DBlackHole()
static const char _data_FX_MODE_2DBLACKHOLE[] PROGMEM = "Black Hole@Fade rate,Outer Y freq.,Outer X freq.,Inner X freq.,Inner Y freq.,Solid,,Blur;!;!;2;pal=11";


////////////////////////////
//     2D Colored Bursts  //
////////////////////////////
void mode_2DColoredBursts() {              // By: ldirko   https://editor.soulmatelights.com/gallery/819-colored-bursts , modified by: Andrew Tuline
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;

  if (SEGENV.call == 0) {
    SEGENV.aux0 = 0; // start with red hue
  }

  bool dot = SEGMENT.check3;
  bool grad = SEGMENT.check1;

  byte numLines = SEGMENT.intensity/16 + 1;

  SEGENV.aux0++;  // hue
  SEGMENT.fadeToBlackBy(40 - SEGMENT.check2 * 8);
  for (size_t i = 0; i < numLines; i++) {
    byte x1 = beatsin8_t(2 + SEGMENT.speed/16, 0, (cols - 1));
    byte x2 = beatsin8_t(1 + SEGMENT.speed/16, 0, (rows - 1));
    byte y1 = beatsin8_t(5 + SEGMENT.speed/16, 0, (cols - 1), 0, i * 24);
    byte y2 = beatsin8_t(3 + SEGMENT.speed/16, 0, (rows - 1), 0, i * 48 + 64);
    uint32_t color = ColorFromPalette(SEGPALETTE, i * 255 / numLines + (SEGENV.aux0&0xFF), 255, LINEARBLEND);

    byte xsteps = abs8(x1 - y1) + 1;
    byte ysteps = abs8(x2 - y2) + 1;
    byte steps = xsteps >= ysteps ? xsteps : ysteps;
    //Draw gradient line
    for (size_t j = 1; j <= steps; j++) {
      uint8_t rate = j * 255 / steps;
      byte dx = lerp8by8(x1, y1, rate);
      byte dy = lerp8by8(x2, y2, rate);
      //SEGMENT.setPixelColorXY(dx, dy, grad ? color_fade(color, (255-rate), true) : color); // use addPixelColorXY for different look
      SEGMENT.addPixelColorXY(dx, dy, color); // use setPixelColorXY for different look
      if (grad) SEGMENT.fadePixelColorXY(dx, dy, rate);
    }

    if (dot) { //add white point at the ends of line
      SEGMENT.setPixelColorXY(x1, x2, WHITE);
      SEGMENT.setPixelColorXY(y1, y2, DARKSLATEGRAY);
    }
  }
  SEGMENT.blur(SEGMENT.custom3>>1, SEGMENT.check2);
} // mode_2DColoredBursts()
static const char _data_FX_MODE_2DCOLOREDBURSTS[] PROGMEM = "Colored Bursts@Speed,# of lines,,,Blur,Gradient,Smear,Dots;;!;2;c3=16";


/////////////////////
//      2D DNA     //
/////////////////////
void mode_2Ddna(void) {         // dna originally by by ldirko at https://pastebin.com/pCkkkzcs. Updated by Preyy. WLED conversion by Andrew Tuline.
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;

  SEGMENT.fadeToBlackBy(64);
  for (int i = 0; i < cols; i++) {
    SEGMENT.setPixelColorXY(i, beatsin8_t(SEGMENT.speed/8, 0, rows-1, 0, i*4    ), ColorFromPalette(SEGPALETTE, i*5+strip.now/17, beatsin8_t(5, 55, 255, 0, i*10), LINEARBLEND));
    SEGMENT.setPixelColorXY(i, beatsin8_t(SEGMENT.speed/8, 0, rows-1, 0, i*4+128), ColorFromPalette(SEGPALETTE, i*5+128+strip.now/17, beatsin8_t(5, 55, 255, 0, i*10+128), LINEARBLEND));
  }
  SEGMENT.blur(SEGMENT.intensity / (8 - (SEGMENT.check1 * 2)), SEGMENT.check1);
} // mode_2Ddna()
static const char _data_FX_MODE_2DDNA[] PROGMEM = "DNA@Scroll speed,Blur,,,,Smear;;!;2;ix=0";

/////////////////////////
//     2D DNA Spiral   //
/////////////////////////
void mode_2DDNASpiral() {               // By: ldirko  https://editor.soulmatelights.com/gallery/512-dna-spiral-variation , modified by: Andrew Tuline
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;

  if (SEGENV.call == 0) {
    SEGMENT.fill(BLACK);
  }

  unsigned speeds = SEGMENT.speed/2 + 7;
  unsigned freq = SEGMENT.intensity/8;

  uint32_t ms = strip.now / 20;
  SEGMENT.fadeToBlackBy(135);

  for (int i = 0; i < rows; i++) {
    int x  = beatsin8_t(speeds, 0, cols - 1, 0, i * freq) + beatsin8_t(speeds - 7, 0, cols - 1, 0, i * freq + 128);
    int x1 = beatsin8_t(speeds, 0, cols - 1, 0, 128 + i * freq) + beatsin8_t(speeds - 7, 0, cols - 1, 0, 128 + 64 + i * freq);
    unsigned hue = (i * 128 / rows) + ms;
    // skip every 4th row every now and then (fade it more)
    if ((i + ms / 8) & 3) {
      // draw a gradient line between x and x1
      x = x / 2; x1 = x1 / 2;
      unsigned steps = abs8(x - x1) + 1;
      bool positive = (x1 >= x);                         // direction of drawing
      for (size_t k = 1; k <= steps; k++) {
        unsigned rate = k * 255 / steps;
        //unsigned dx = lerp8by8(x, x1, rate);
        unsigned dx = positive? (x + k-1) : (x - k+1);   // behaves the same as "lerp8by8" but does not create holes
        //SEGMENT.setPixelColorXY(dx, i, ColorFromPalette(SEGPALETTE, hue, 255, LINEARBLEND).nscale8_video(rate));
        SEGMENT.addPixelColorXY(dx, i, ColorFromPalette(SEGPALETTE, hue, 255, LINEARBLEND)); // use setPixelColorXY for different look
        SEGMENT.fadePixelColorXY(dx, i, rate);
      }
      SEGMENT.setPixelColorXY(x, i, DARKSLATEGRAY);
      SEGMENT.setPixelColorXY(x1, i, WHITE);
    }
  }
  SEGMENT.blur(((uint16_t)SEGMENT.custom1 * 3) / (6 + SEGMENT.check1), SEGMENT.check1);
} // mode_2DDNASpiral()
static const char _data_FX_MODE_2DDNASPIRAL[] PROGMEM = "DNA Spiral@Scroll speed,Y frequency,Blur,,,Smear;;!;2;c1=0";


/////////////////////////
//     2D Drift        //
/////////////////////////
void mode_2DDrift() {              // By: Stepko   https://editor.soulmatelights.com/gallery/884-drift , Modified by: Andrew Tuline
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;

  const int colsCenter = (cols>>1) + (cols%2);
  const int rowsCenter = (rows>>1) + (rows%2);

  SEGMENT.fadeToBlackBy(128);
  const float maxDim = MAX(cols, rows)/2;
  unsigned long t = strip.now / (32 - (SEGMENT.speed>>3));
  unsigned long t_20 = t/20; // softhack007: pre-calculating this gives about 10% speedup
  for (float i = 1.0f; i < maxDim; i += 0.25f) {
    float angle = radians(t * (maxDim - i));
    int mySin = sin_t(angle) * i;
    int myCos = cos_t(angle) * i;
    SEGMENT.setPixelColorXY(colsCenter + mySin, rowsCenter + myCos, ColorFromPalette(SEGPALETTE, (i * 20) + t_20, 255, LINEARBLEND));
    if (SEGMENT.check1) SEGMENT.setPixelColorXY(colsCenter + myCos, rowsCenter + mySin, ColorFromPalette(SEGPALETTE, (i * 20) + t_20, 255, LINEARBLEND));
  }
  SEGMENT.blur(SEGMENT.intensity>>(3 - SEGMENT.check2), SEGMENT.check2);
} // mode_2DDrift()
static const char _data_FX_MODE_2DDRIFT[] PROGMEM = "Drift@Rotation speed,Blur,,,,Twin,Smear;;!;2;ix=0";


//////////////////////////
//     2D Firenoise     //
//////////////////////////
void mode_2Dfirenoise(void) {               // firenoise2d. By Andrew Tuline. Yet another short routine.
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;

  if (SEGENV.call == 0) {
    SEGMENT.fill(BLACK);
  }

  unsigned xscale = SEGMENT.intensity*4;
  unsigned yscale = SEGMENT.speed*8;
  unsigned indexx = 0;

  CRGBPalette16 pal = SEGMENT.check1 ? SEGPALETTE : CRGBPalette16(CRGB::Black,     CRGB::Black,      CRGB::Black,  CRGB::Black,
                                                                  CRGB::Red,       CRGB::Red,        CRGB::Red,    CRGB::DarkOrange,
                                                                  CRGB::DarkOrange,CRGB::DarkOrange, CRGB::Orange, CRGB::Orange,
                                                                  CRGB::Yellow,    CRGB::Orange,     CRGB::Yellow, CRGB::Yellow);
  for (int j=0; j < cols; j++) {
    for (int i=0; i < rows; i++) {
      indexx = perlin8(j*yscale*rows/255, i*xscale+strip.now/4);                                               // We're moving along our Perlin map.
      SEGMENT.setPixelColorXY(j, i, ColorFromPalette(pal, min(i*indexx/11, 225U), i*255/rows, LINEARBLEND));   // With that value, look up the 8 bit colour palette value and assign it to the current LED.    
    } // for i
  } // for j
} // mode_2Dfirenoise()
static const char _data_FX_MODE_2DFIRENOISE[] PROGMEM = "Firenoise@X scale,Y scale,,,,Palette;;!;2;pal=66";


//////////////////////////////
//     2D Frizzles          //
//////////////////////////////
void mode_2DFrizzles(void) {                 // By: Stepko https://editor.soulmatelights.com/gallery/640-color-frizzles , Modified by: Andrew Tuline
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;

  SEGMENT.fadeToBlackBy(16 + SEGMENT.check1 * 10);
  for (size_t i = 8; i > 0; i--) {
    SEGMENT.addPixelColorXY(beatsin8_t(SEGMENT.speed/8 + i, 0, cols - 1),
                            beatsin8_t(SEGMENT.intensity/8 - i, 0, rows - 1),
                            ColorFromPalette(SEGPALETTE, beatsin8_t(12, 0, 255), 255, LINEARBLEND));
  }
  SEGMENT.blur(SEGMENT.custom1 >> (3 + SEGMENT.check1), SEGMENT.check1);
} // mode_2DFrizzles()
static const char _data_FX_MODE_2DFRIZZLES[] PROGMEM = "Frizzles@X frequency,Y frequency,Blur,,,Smear;;!;2";


///////////////////////////////////////////
//   2D Cellular Automata Game of life   //
///////////////////////////////////////////
typedef struct Cell {
    uint8_t alive : 1, faded : 1, toggleStatus : 1, edgeCell: 1, oscillatorCheck : 1, spaceshipCheck : 1, unused : 2;
} Cell;

void mode_2Dgameoflife(void) { // Written by Ewoud Wijma, inspired by https://natureofcode.com/book/chapter-7-cellular-automata/ 
                                   // and https://github.com/DougHaber/nlife-color , Modified By: Brandon Butler
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up
  const int cols = SEG_W, rows = SEG_H;
  const unsigned maxIndex = cols * rows;

  if (!SEGENV.allocateData(SEGMENT.length() * sizeof(Cell))) FX_FALLBACK_STATIC; // allocation failed

  Cell *cells = reinterpret_cast<Cell*> (SEGENV.data);

  uint16_t& generation = SEGENV.aux0, &gliderLength = SEGENV.aux1; // rename aux variables for clarity
  bool mutate = SEGMENT.check3;
  uint8_t blur = map(SEGMENT.custom1, 0, 255, 255, 4);

  uint32_t bgColor    = SEGCOLOR(1);
  uint32_t birthColor = SEGMENT.color_from_palette(128, false, PALETTE_SOLID_WRAP, 255);

  bool setup = SEGENV.call == 0;
  if (setup) {
    // Calculate glider length LCM(rows,cols)*4 once
    unsigned a = rows, b = cols;
    while (b) { unsigned t = b; b = a % b; a = t; }
    gliderLength = (cols * rows / a) << 2;
  }

  if (abs(long(strip.now) - long(SEGENV.step)) > 2000) SEGENV.step = 0; // Timebase jump fix
  bool paused = SEGENV.step > strip.now;

  // Setup New Game of Life
  if ((!paused && generation == 0) || setup) {
    SEGENV.step = strip.now + 1280; // show initial state for 1.28 seconds
    generation = 1;
    paused = true;
    //Setup Grid
    memset(cells, 0, maxIndex * sizeof(Cell));

    for (unsigned i = 0; i < maxIndex; i++) {
      bool isAlive = !hw_random8(3); // ~33%
      cells[i].alive = isAlive;
      cells[i].faded = !isAlive;
      unsigned x = i % cols, y = i / cols;
      cells[i].edgeCell = (x == 0 || x == cols-1 || y == 0 || y == rows-1);

      SEGMENT.setPixelColor(i, isAlive ? SEGMENT.color_from_palette(hw_random8(), false, PALETTE_SOLID_WRAP, 0) : bgColor);
    }
  }

  if (paused || (strip.now - SEGENV.step < 1000 / map(SEGMENT.speed,0,255,1,42))) {
    // Redraw if paused or between updates to remove blur
    for (unsigned i = maxIndex; i--; ) {
      if (!cells[i].alive) {
        uint32_t cellColor = SEGMENT.getPixelColor(i);
        if (cellColor != bgColor) {
          uint32_t newColor;
          bool needsColor = false;
          if (cells[i].faded) { newColor = bgColor; needsColor = true; }
          else {
            uint32_t blended = color_blend(cellColor, bgColor, 2);
            if (blended == cellColor) { blended = bgColor; cells[i].faded = 1; }
            newColor = blended; needsColor = true;
          }
          if (needsColor) SEGMENT.setPixelColor(i, newColor);
        }
      }
    }
    return;
  }

  // Repeat detection
  bool updateOscillator = generation % 16 == 0;
  bool updateSpaceship  = gliderLength && generation % gliderLength == 0;
  bool repeatingOscillator = true, repeatingSpaceship = true, emptyGrid = true;

  unsigned cIndex = maxIndex-1;
  for (unsigned y = rows; y--; ) for (unsigned x = cols; x--; cIndex--) {
    Cell& cell = cells[cIndex];

    if (cell.alive) emptyGrid = false;
    if (cell.oscillatorCheck != cell.alive) repeatingOscillator = false;
    if (cell.spaceshipCheck  != cell.alive) repeatingSpaceship  = false;
    if (updateOscillator) cell.oscillatorCheck = cell.alive;
    if (updateSpaceship)  cell.spaceshipCheck  = cell.alive;

    unsigned neighbors = 0, aliveParents = 0, parentIdx[3];
    // Count alive neighbors
    for (int i = -1; i <= 1; i++) for (int j = -1; j <= 1; j++) if (i || j) {
      int nX = x + j, nY = y + i;
      if (cell.edgeCell) {
        nX = (nX + cols) % cols;
        nY = (nY + rows) % rows;
      }
      unsigned nIndex = nX + nY * cols;
      Cell& neighbor = cells[nIndex];
      if (neighbor.alive) {
        neighbors++;
        if (!neighbor.toggleStatus && neighbors < 4) { // Alive and not dying
          parentIdx[aliveParents++] = nIndex;
        }
      }
    }

    uint32_t newColor;
    bool needsColor = false;

    if (cell.alive && (neighbors < 2 || neighbors > 3)) { // Loneliness or Overpopulation
      cell.toggleStatus = 1;
      if (blur == 255) cell.faded = 1;
      newColor = cell.faded ? bgColor : color_blend(SEGMENT.getPixelColor(cIndex), bgColor, blur);
      needsColor = true;
    }
    else if (!cell.alive) {
      byte mutationRoll = mutate ? hw_random8(128) : 1; // if 0: 3 neighbor births fail and 2 neighbor births mutate
      if ((neighbors == 3 && mutationRoll) || (mutate && neighbors == 2 && !mutationRoll)) { // Reproduction or Mutation
        cell.toggleStatus = 1;
        cell.faded = 0;

        if (aliveParents) {
          // Set color based on random neighbor
          unsigned parentIndex = parentIdx[hw_random8(aliveParents)];
          birthColor = SEGMENT.getPixelColor(parentIndex);
        }
        newColor = birthColor;
        needsColor = true;
      }
      else if (!cell.faded) {// No change, fade dead cells
          uint32_t cellColor = SEGMENT.getPixelColor(cIndex);
          uint32_t blended = color_blend(cellColor, bgColor, blur);
          if (blended == cellColor) { blended = bgColor; cell.faded = 1; }
          newColor = blended;
          needsColor = true;
      }
    }

    if (needsColor) SEGMENT.setPixelColor(cIndex, newColor);
  }
  // Loop through cells, if toggle, swap alive status
  for (unsigned i = maxIndex; i--; ) {
    cells[i].alive ^= cells[i].toggleStatus;
    cells[i].toggleStatus = 0;
  }

  if (repeatingOscillator || repeatingSpaceship || emptyGrid) {
    generation = 0; // reset on next call
    SEGENV.step += 1024; // pause final generation for ~1 second
  }
  else {
    ++generation;
    SEGENV.step = strip.now;
  }
} // mode_2Dgameoflife()
static const char _data_FX_MODE_2DGAMEOFLIFE[] PROGMEM = "Game Of Life@!,,Blur,,,,,Mutation;!,!;!;2;pal=11,sx=128";


/////////////////////////
//     2D Hiphotic     //
/////////////////////////
void mode_2DHiphotic() {                        //  By: ldirko  https://editor.soulmatelights.com/gallery/810 , Modified by: Andrew Tuline
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;
  const uint32_t a = strip.now / ((SEGMENT.custom3>>1)+1);

  for (int x = 0; x < cols; x++) {
    for (int y = 0; y < rows; y++) {
      SEGMENT.setPixelColorXY(x, y, SEGMENT.color_from_palette(sin8_t(cos8_t(x * SEGMENT.speed/16 + a / 3) + sin8_t(y * SEGMENT.intensity/16 + a / 4) + a), false, PALETTE_SOLID_WRAP, 0));
    }
  }
} // mode_2DHiphotic()
static const char _data_FX_MODE_2DHIPHOTIC[] PROGMEM = "Hiphotic@X scale,Y scale,,,Speed;!;!;2";


/////////////////////////
//     2D Julia        //
/////////////////////////
// Sliders are:
// intensity = Maximum number of iterations per pixel.
// Custom1 = Location of X centerpoint
// Custom2 = Location of Y centerpoint
// Custom3 = Size of the area (small value = smaller area)
typedef struct Julia {
  float xcen;
  float ycen;
  float xymag;
} julia;

void mode_2DJulia(void) {                           // An animated Julia set by Andrew Tuline.
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;

  if (!SEGENV.allocateData(sizeof(julia))) FX_FALLBACK_STATIC;
  Julia* julias = reinterpret_cast<Julia*>(SEGENV.data);

  float reAl;
  float imAg;

  if (SEGENV.call == 0) {           // Reset the center if we've just re-started this animation.
    julias->xcen = 0.;
    julias->ycen = 0.;
    julias->xymag = 1.0;

    SEGMENT.custom1 = 128;              // Make sure the location widgets are centered to start.
    SEGMENT.custom2 = 128;
    SEGMENT.custom3 = 16;
    SEGMENT.intensity = 24;
  }

  julias->xcen  = julias->xcen  + (float)(SEGMENT.custom1 - 128)/100000.f;
  julias->ycen  = julias->ycen  + (float)(SEGMENT.custom2 - 128)/100000.f;
  julias->xymag = julias->xymag + (float)((SEGMENT.custom3 - 16)<<3)/100000.f; // reduced resolution slider
  if (julias->xymag < 0.01f) julias->xymag = 0.01f;
  if (julias->xymag > 1.0f) julias->xymag = 1.0f;

  float xmin = julias->xcen - julias->xymag;
  float xmax = julias->xcen + julias->xymag;
  float ymin = julias->ycen - julias->xymag;
  float ymax = julias->ycen + julias->xymag;

  // Whole set should be within -1.2,1.2 to -.8 to 1.
  xmin = constrain(xmin, -1.2f, 1.2f);
  xmax = constrain(xmax, -1.2f, 1.2f);
  ymin = constrain(ymin, -0.8f, 1.0f);
  ymax = constrain(ymax, -0.8f, 1.0f);

  float dx;                       // Delta x is mapped to the matrix size.
  float dy;                       // Delta y is mapped to the matrix size.

  int maxIterations = 15;         // How many iterations per pixel before we give up. Make it 8 bits to match our range of colours.
  float maxCalc = 16.0;           // How big is each calculation allowed to be before we give up.

  maxIterations = SEGMENT.intensity/2;


  // Resize section on the fly for some animaton.
  reAl = -0.94299f;               // PixelBlaze example
  imAg = 0.3162f;

  reAl += (float)sin16_t(strip.now * 34) / 655340.f;
  imAg += (float)sin16_t(strip.now * 26) / 655340.f;

  dx = (xmax - xmin) / (cols);     // Scale the delta x and y values to our matrix size.
  dy = (ymax - ymin) / (rows);

  // Start y
  float y = ymin;
  for (int j = 0; j < rows; j++) {

    // Start x
    float x = xmin;
    for (int i = 0; i < cols; i++) {

      // Now we test, as we iterate z = z^2 + c does z tend towards infinity?
      float a = x;
      float b = y;
      int iter = 0;

      while (iter < maxIterations) {    // Here we determine whether or not we're out of bounds.
        float aa = a * a;
        float bb = b * b;
        float len = aa + bb;
        if (len > maxCalc) {            // |z| = sqrt(a^2+b^2) OR z^2 = a^2+b^2 to save on having to perform a square root.
          break;  // Bail
        }

       // This operation corresponds to z -> z^2+c where z=a+ib c=(x,y). Remember to use 'foil'.
        b = 2*a*b + imAg;
        a = aa - bb + reAl;
        iter++;
      } // while

      // We color each pixel based on how long it takes to get to infinity, or black if it never gets there.
      if (iter == maxIterations) {
        SEGMENT.setPixelColorXY(i, j, 0);
      } else {
        SEGMENT.setPixelColorXY(i, j, SEGMENT.color_from_palette(iter*255/maxIterations, false, PALETTE_SOLID_WRAP, 0));
      }
      x += dx;
    }
    y += dy;
  }
  if(SEGMENT.check1)
    SEGMENT.blur(100, true);
} // mode_2DJulia()
static const char _data_FX_MODE_2DJULIA[] PROGMEM = "Julia@,Max iterations per pixel,X center,Y center,Area size, Blur;!;!;2;ix=24,c1=128,c2=128,c3=16";


//////////////////////////////
//     2D Lissajous         //
//////////////////////////////
void mode_2DLissajous(void) {            // By: Andrew Tuline
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;

  SEGMENT.fadeToBlackBy(SEGMENT.intensity);
  uint_fast16_t phase = (strip.now * (1 + SEGENV.custom3)) /32;  // allow user to control rotation speed

  //for (int i=0; i < 4*(cols+rows); i ++) {
  for (int i=0; i < 256; i ++) {
    //float xlocn = float(sin8_t(now/4+i*(SEGMENT.speed>>5))) / 255.0f;
    //float ylocn = float(cos8_t(now/4+i*2)) / 255.0f;
    uint_fast8_t xlocn = sin8_t(phase/2 + (i*SEGMENT.speed)/32);
    uint_fast8_t ylocn = cos8_t(phase/2 + i*2);
    xlocn = (cols < 2) ? 1 : (map(2*xlocn, 0,511, 0,2*(cols-1)) +1) /2;    // softhack007: "(2* ..... +1) /2" for proper rounding
    ylocn = (rows < 2) ? 1 : (map(2*ylocn, 0,511, 0,2*(rows-1)) +1) /2;    // "rows > 1" is needed to avoid div/0 in map()
    SEGMENT.setPixelColorXY((uint8_t)xlocn, (uint8_t)ylocn, SEGMENT.color_from_palette(strip.now/100+i, false, PALETTE_SOLID_WRAP, 0));
  }
  SEGMENT.blur(SEGMENT.custom1 >> (1 + SEGMENT.check1 * 3), SEGMENT.check1);
} // mode_2DLissajous()
static const char _data_FX_MODE_2DLISSAJOUS[] PROGMEM = "Lissajous@X frequency,Fade rate,Blur,,Speed,Smear;!;!;2;c1=0";


///////////////////////
//    2D Matrix      //
///////////////////////
void mode_2Dmatrix(void) {                  // Matrix2D. By Jeremy Williams. Adapted by Andrew Tuline & improved by merkisoft and ewowi, and softhack007.
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;
  const auto XY = [&](int x, int y) { return (x%cols) + (y%rows) * cols; };

  unsigned dataSize = (SEGMENT.length()+7) >> 3; //1 bit per LED for trails
  if (!SEGENV.allocateData(dataSize)) FX_FALLBACK_STATIC; //allocation failed

  if (SEGENV.call == 0) {
    SEGMENT.fill(BLACK);
    SEGENV.step = 0;
  }

  uint8_t fade = map(SEGMENT.custom1, 0, 255, 30, 250);    // equals trail size
  uint8_t speed = (256-SEGMENT.speed) >> map(min(rows, 150), 0, 150, 0, 3);    // slower speeds for small displays

  uint32_t spawnColor;
  uint32_t trailColor;
  if (SEGMENT.check1) {
    spawnColor = SEGCOLOR(0);
    trailColor = SEGCOLOR(1);
  } else {
    spawnColor = RGBW32(gamma8inv(175), gamma8inv(255), gamma8inv(175), 0); // use gamma inversion to restor original pre 16.0 looks
    trailColor = RGBW32(gamma8inv(27),  gamma8inv(130), gamma8inv(39),  0);
  }

  bool emptyScreen = true;
  if (strip.now - SEGENV.step >= speed) {
    SEGENV.step = strip.now;
    // move pixels one row down. Falling codes keep color and add trail pixels; all others pixels are faded
    // TODO: it would be better to paint trails idividually instead of relying on fadeToBlackBy()
    SEGMENT.fadeToBlackBy(fade);
    for (int row = rows-1; row >= 0; row--) {
      for (int col = 0; col < cols; col++) {
        unsigned index = XY(col, row) >> 3;
        unsigned bitNum = XY(col, row) & 0x07;
        if (bitRead(SEGENV.data[index], bitNum)) {
          SEGMENT.setPixelColorXY(col, row, trailColor);  // create trail
          bitClear(SEGENV.data[index], bitNum);
          if (row < rows-1) {
            SEGMENT.setPixelColorXY(col, row+1, spawnColor);
            index = XY(col, row+1) >> 3;
            bitNum = XY(col, row+1) & 0x07;
            bitSet(SEGENV.data[index], bitNum);
            emptyScreen = false;
          }
        }
      }
    }

    // spawn new falling code
    if (hw_random8() <= SEGMENT.intensity || emptyScreen) {
      uint8_t spawnX = hw_random8(cols);
      SEGMENT.setPixelColorXY(spawnX, 0, spawnColor);
      // update hint for next run
      unsigned index = XY(spawnX, 0) >> 3;
      unsigned bitNum = XY(spawnX, 0) & 0x07;
      bitSet(SEGENV.data[index], bitNum);
    }
  }
} // mode_2Dmatrix()
static const char _data_FX_MODE_2DMATRIX[] PROGMEM = "Matrix@!,Spawning rate,Trail,,,Custom color;Spawn,Trail;;2";


/////////////////////////
//     2D Metaballs    //
/////////////////////////
void mode_2Dmetaballs(void) {   // Metaballs by Stefan Petrick. Cannot have one of the dimensions be 2 or less. Adapted by Andrew Tuline.
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;

  float speed = 0.25f * (1+(SEGMENT.speed>>6));

  // get some 2 random moving points
  int x2 = map(perlin8(strip.now * speed, 25355, 685), 0, 255, 0, cols-1);
  int y2 = map(perlin8(strip.now * speed, 355, 11685), 0, 255, 0, rows-1);

  int x3 = map(perlin8(strip.now * speed, 55355, 6685), 0, 255, 0, cols-1);
  int y3 = map(perlin8(strip.now * speed, 25355, 22685), 0, 255, 0, rows-1);

  // and one Lissajou function
  int x1 = beatsin8_t(23 * speed, 0, cols-1);
  int y1 = beatsin8_t(28 * speed, 0, rows-1);

  for (int y = 0; y < rows; y++) {
    for (int x = 0; x < cols; x++) {
      // calculate distances of the 3 points from actual pixel
      // and add them together with weightening
      unsigned dx = abs(x - x1);
      unsigned dy = abs(y - y1);
      unsigned dist = 2 * sqrt32_bw((dx * dx) + (dy * dy));

      dx = abs(x - x2);
      dy = abs(y - y2);
      dist += sqrt32_bw((dx * dx) + (dy * dy));

      dx = abs(x - x3);
      dy = abs(y - y3);
      dist += sqrt32_bw((dx * dx) + (dy * dy));

      // inverse result
      int color = dist ? 1000 / dist : 255;

      // map color between thresholds
      if (color > 0 and color < 60) {
        SEGMENT.setPixelColorXY(x, y, SEGMENT.color_from_palette(map(color * 9, 9, 531, 0, 255), false, PALETTE_SOLID_WRAP, 0));
      } else {
        SEGMENT.setPixelColorXY(x, y, SEGMENT.color_from_palette(0, false, PALETTE_SOLID_WRAP, 0));
      }
      // show the 3 points, too
      SEGMENT.setPixelColorXY(x1, y1, WHITE);
      SEGMENT.setPixelColorXY(x2, y2, WHITE);
      SEGMENT.setPixelColorXY(x3, y3, WHITE);
    }
  }
} // mode_2Dmetaballs()
static const char _data_FX_MODE_2DMETABALLS[] PROGMEM = "Metaballs@!;;!;2";


//////////////////////
//    2D Noise      //
//////////////////////
void mode_2Dnoise(void) {                  // By Andrew Tuline
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;

  const unsigned scale  = SEGMENT.intensity+2;

  for (int y = 0; y < rows; y++) {
    for (int x = 0; x < cols; x++) {
      uint8_t pixelHue8 = perlin8(x * scale, y * scale, strip.now / (16 - SEGMENT.speed/16));
      SEGMENT.setPixelColorXY(x, y, ColorFromPalette(SEGPALETTE, pixelHue8));
    }
  }
} // mode_2Dnoise()
static const char _data_FX_MODE_2DNOISE[] PROGMEM = "Noise2D@!,Scale;;!;2";


//////////////////////////////
//     2D Plasma Ball       //
//////////////////////////////
void mode_2DPlasmaball(void) {                   // By: Stepko https://editor.soulmatelights.com/gallery/659-plasm-ball , Modified by: Andrew Tuline
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;

  SEGMENT.fadeToBlackBy(SEGMENT.custom1>>2);
  uint_fast32_t t = (strip.now * 8) / (256 - SEGMENT.speed);  // optimized to avoid float
  for (int i = 0; i < cols; i++) {
    unsigned thisVal = perlin8(i * 30, t, t);
    unsigned thisMax = map(thisVal, 0, 255, 0, cols-1);
    for (int j = 0; j < rows; j++) {
      unsigned thisVal_ = perlin8(t, j * 30, t);
      unsigned thisMax_ = map(thisVal_, 0, 255, 0, rows-1);
      int x = (i + thisMax_ - cols / 2);
      int y = (j + thisMax - cols / 2);
      int cx = (i + thisMax_);
      int cy = (j + thisMax);

      SEGMENT.addPixelColorXY(i, j, ((x - y > -2) && (x - y < 2)) ||
                                    ((cols - 1 - x - y) > -2 && (cols - 1 - x - y < 2)) ||
                                    (cols - cx == 0) ||
                                    (cols - 1 - cx == 0) ||
                                    ((rows - cy == 0) ||
                                    (rows - 1 - cy == 0)) ? ColorFromPalette(SEGPALETTE, beat8(5), thisVal, LINEARBLEND) : CRGB::Black);
    }
  }
  SEGMENT.blur(SEGMENT.custom2>>5);
} // mode_2DPlasmaball()
static const char _data_FX_MODE_2DPLASMABALL[] PROGMEM = "Plasma Ball@Speed,,Fade,Blur;;!;2";


////////////////////////////////
//  2D Polar Lights           //
////////////////////////////////

void mode_2DPolarLights(void) {        // By: Kostyantyn Matviyevskyy  https://editor.soulmatelights.com/gallery/762-polar-lights , Modified by: Andrew Tuline & @dedehai (palette support)
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;

  if (SEGENV.call == 0) {
    SEGMENT.fill(BLACK);
    SEGENV.step = 0;
  }

  float adjustHeight = (float)map(rows, 8, 32, 28, 12); // maybe use mapf() ???
  unsigned adjScale = map(cols, 8, 64, 310, 63);
  unsigned _scale = map(SEGMENT.intensity, 0, 255, 30, adjScale);
  int _speed = map(SEGMENT.speed, 0, 255, 128, 16);

  for (int x = 0; x < cols; x++) {
    for (int y = 0; y < rows; y++) {
      SEGENV.step++;
      uint8_t palindex = qsub8(perlin8((SEGENV.step%2) + x * _scale, y * 16 + SEGENV.step % 16, SEGENV.step / _speed), fabsf((float)rows / 2.0f - (float)y) * adjustHeight);
      uint8_t palbrightness = palindex;
      if(SEGMENT.check1) palindex = 255 - palindex; //flip palette
      SEGMENT.setPixelColorXY(x, y, SEGMENT.color_from_palette(palindex, false, false, 255, palbrightness));
    }
  }
} // mode_2DPolarLights()
static const char _data_FX_MODE_2DPOLARLIGHTS[] PROGMEM = "Polar Lights@!,Scale,,,,Flip Palette;;!;2;pal=71";


/////////////////////////
//     2D Pulser       //
/////////////////////////
void mode_2DPulser(void) {                       // By: ldirko   https://editor.soulmatelights.com/gallery/878-pulse-test , modifed by: Andrew Tuline
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;

  SEGMENT.fadeToBlackBy(8 - (SEGMENT.intensity>>5));
  uint32_t a = strip.now / (18 - SEGMENT.speed / 16);
  int x = (a / 14) % cols;
  int y = map((sin8_t(a * 5) + sin8_t(a * 4) + sin8_t(a * 2)), 0, 765, rows-1, 0);
  SEGMENT.setPixelColorXY(x, y, ColorFromPalette(SEGPALETTE, map(y, 0, rows-1, 0, 255), 255, LINEARBLEND));

  SEGMENT.blur(SEGMENT.intensity>>4);
} // mode_2DPulser()
static const char _data_FX_MODE_2DPULSER[] PROGMEM = "Pulser@!,Blur;;!;2";


/////////////////////////
//     2D Sindots      //
/////////////////////////
void mode_2DSindots(void) {                             // By: ldirko   https://editor.soulmatelights.com/gallery/597-sin-dots , modified by: Andrew Tuline
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;

  if (SEGENV.call == 0) {
    SEGMENT.fill(BLACK);
  }

  SEGMENT.fadeToBlackBy((SEGMENT.custom1>>3) + (SEGMENT.check1 * 24));

  byte t1 = strip.now / (257 - SEGMENT.speed); // 20;
  byte t2 = sin8_t(t1) / 4 * 2;
  for (int i = 0; i < 13; i++) {
    int x = sin8_t(t1 + i * SEGMENT.intensity/8)*(cols-1)/255;  // max index now 255x15/255=15!
    int y = sin8_t(t2 + i * SEGMENT.intensity/8)*(rows-1)/255;  // max index now 255x15/255=15!
    SEGMENT.setPixelColorXY(x, y, ColorFromPalette(SEGPALETTE, i * 255 / 13, 255, LINEARBLEND));
  }
  SEGMENT.blur(SEGMENT.custom2 >> (3 + SEGMENT.check1), SEGMENT.check1);
} // mode_2DSindots()
static const char _data_FX_MODE_2DSINDOTS[] PROGMEM = "Sindots@!,Dot distance,Fade rate,Blur,,Smear;;!;2;";


//////////////////////////////
//     2D Squared Swirl     //
//////////////////////////////
// custom3 affects the blur amount.
void mode_2Dsquaredswirl(void) {            // By: Mark Kriegsman. https://gist.github.com/kriegsman/368b316c55221134b160
                                                          // Modifed by: Andrew Tuline
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;

  const uint8_t kBorderWidth = 2;

  SEGMENT.fadeToBlackBy(1 + SEGMENT.intensity / 5);
  SEGMENT.blur(SEGMENT.custom3>>1);

  // Use two out-of-sync sine waves
  int i = beatsin8_t(19, kBorderWidth, cols-kBorderWidth);
  int j = beatsin8_t(22, kBorderWidth, cols-kBorderWidth);
  int k = beatsin8_t(17, kBorderWidth, cols-kBorderWidth);
  int m = beatsin8_t(18, kBorderWidth, rows-kBorderWidth);
  int n = beatsin8_t(15, kBorderWidth, rows-kBorderWidth);
  int p = beatsin8_t(20, kBorderWidth, rows-kBorderWidth);

  SEGMENT.addPixelColorXY(i, m, ColorFromPalette(SEGPALETTE, strip.now/29, 255, LINEARBLEND));
  SEGMENT.addPixelColorXY(j, n, ColorFromPalette(SEGPALETTE, strip.now/41, 255, LINEARBLEND));
  SEGMENT.addPixelColorXY(k, p, ColorFromPalette(SEGPALETTE, strip.now/73, 255, LINEARBLEND));
} // mode_2Dsquaredswirl()
static const char _data_FX_MODE_2DSQUAREDSWIRL[] PROGMEM = "Squared Swirl@,Fade,,,Blur;;!;2";


//////////////////////////////
//     2D Sun Radiation     //
//////////////////////////////
void mode_2DSunradiation(void) {                   // By: ldirko https://editor.soulmatelights.com/gallery/599-sun-radiation  , modified by: Andrew Tuline
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;

  if (!SEGENV.allocateData(sizeof(byte)*(cols+2)*(rows+2))) FX_FALLBACK_STATIC; //allocation failed
  byte *bump = reinterpret_cast<byte*>(SEGENV.data);

  if (SEGENV.call == 0) {
    SEGMENT.fill(BLACK);
  }

  unsigned long t = strip.now / 4;
  unsigned index = 0;
  uint8_t someVal = SEGMENT.speed/4;             // Was 25.
  for (int j = 0; j < (rows + 2); j++) {
    for (int i = 0; i < (cols + 2); i++) {
      byte col = ((int16_t)perlin8(i * someVal, j * someVal, t) - 127) >> 2; // about +/- 32
      bump[index++] = col;
    }
  }

  int yindex = cols + 3;
  int vly = -(rows / 2 + 1);
  for (int y = 0; y < rows; y++) {
    ++vly;
    int vlx = -(cols / 2 + 1);
    for (int x = 0; x < cols; x++) {
      ++vlx;
      int nx = bump[x + yindex + 1] - bump[x + yindex - 1];
      int ny = bump[x + yindex + (cols + 2)] - bump[x + yindex - (cols + 2)];
      unsigned difx = abs8(vlx * 7 - nx);
      unsigned dify = abs8(vly * 7 - ny);
      int temp = difx * difx + dify * dify;
      int col = 255 - temp / 8; //8 its a size of effect
      if (col < 0) col = 0;
      SEGMENT.setPixelColorXY(x, y, HeatColor(col / (3.0f-(float)(SEGMENT.intensity)/128.f)));
    }
    yindex += (cols + 2);
  }
} // mode_2DSunradiation()
static const char _data_FX_MODE_2DSUNRADIATION[] PROGMEM = "Sun Radiation@Variance,Brightness;;;2";


/////////////////////////
//     2D Tartan       //
/////////////////////////
void mode_2Dtartan(void) {          // By: Elliott Kember  https://editor.soulmatelights.com/gallery/3-tartan , Modified by: Andrew Tuline
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;

  if (SEGENV.call == 0) {
    SEGMENT.fill(BLACK);
  }

  uint8_t hue, bri;
  size_t intensity;
  int offsetX = beatsin16_t(3, -360, 360);
  int offsetY = beatsin16_t(2, -360, 360);
  int sharpness = SEGMENT.custom3 / 8; // 0-3

  for (int x = 0; x < cols; x++) {
    for (int y = 0; y < rows; y++) {
      hue = x * beatsin16_t(10, 1, 10) + offsetY;
      intensity = bri = sin8_t(x * SEGMENT.speed/2 + offsetX);
      for (int i=0; i<sharpness; i++) intensity *= bri;
      intensity >>= 8*sharpness;
      SEGMENT.setPixelColorXY(x, y, ColorFromPalette(SEGPALETTE, hue, intensity, LINEARBLEND));
      hue = y * 3 + offsetX;
      intensity = bri = sin8_t(y * SEGMENT.intensity/2 + offsetY);
      for (int i=0; i<sharpness; i++) intensity *= bri;
      intensity >>= 8*sharpness;
      SEGMENT.addPixelColorXY(x, y, ColorFromPalette(SEGPALETTE, hue, intensity, LINEARBLEND));
    }
  }
} // mode_2DTartan()
static const char _data_FX_MODE_2DTARTAN[] PROGMEM = "Tartan@X scale,Y scale,,,Sharpness;;!;2";


/////////////////////////
//     2D spaceships   //
/////////////////////////
void mode_2Dspaceships(void) {    //// Space ships by stepko (c)05.02.21 [https://editor.soulmatelights.com/gallery/639-space-ships], adapted by Blaz Kristan (AKA blazoncek)
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;

  uint32_t tb = strip.now >> 12;  // every ~4s
  if (tb > SEGENV.step) {
    int dir = ++SEGENV.aux0;
    dir  += (int)hw_random8(3)-1;
    if      (dir > 7) SEGENV.aux0 = 0;
    else if (dir < 0) SEGENV.aux0 = 7;
    else              SEGENV.aux0 = dir;
    SEGENV.step = tb + hw_random8(4);
  }

  SEGMENT.fadeToBlackBy(map(SEGMENT.speed, 0, 255, 248, 16));
  SEGMENT.move(SEGENV.aux0, 1);

  for (size_t i = 0; i < 8; i++) {
    int x = beatsin8_t(12 + i, 2, cols - 3);
    int y = beatsin8_t(15 + i, 2, rows - 3);
    uint32_t color = ColorFromPalette(SEGPALETTE, beatsin8_t(12 + i, 0, 255), 255);
    SEGMENT.addPixelColorXY(x, y, color);
    if (cols > 24 || rows > 24) {
      SEGMENT.addPixelColorXY(x+1, y, color);
      SEGMENT.addPixelColorXY(x-1, y, color);
      SEGMENT.addPixelColorXY(x, y+1, color);
      SEGMENT.addPixelColorXY(x, y-1, color);
    }
  }
  SEGMENT.blur(SEGMENT.intensity >> 3, SEGMENT.check1);
}
static const char _data_FX_MODE_2DSPACESHIPS[] PROGMEM = "Spaceships@!,Blur,,,,Smear;;!;2";


/////////////////////////
//     2D Crazy Bees   //
/////////////////////////
//// Crazy bees by stepko (c)12.02.21 [https://editor.soulmatelights.com/gallery/651-crazy-bees], adapted by Blaz Kristan (AKA blazoncek), improved by @dedehai
#define MAX_BEES 5
void mode_2Dcrazybees(void) {
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;

  byte n = MIN(MAX_BEES, (rows * cols) / 256 + 1);

  typedef struct Bee {
    uint8_t posX, posY, aimX, aimY, hue;
    int8_t deltaX, deltaY, signX, signY, error;
    void aimed(uint16_t w, uint16_t h) {
      //prng.setSeed(millis());
      aimX   = prng.random8(0, w);
      aimY   = prng.random8(0, h);
      hue    = prng.random8();
      deltaX = abs(aimX - posX);
      deltaY = abs(aimY - posY);
      signX  = posX < aimX ? 1 : -1;
      signY  = posY < aimY ? 1 : -1;
      error  = deltaX - deltaY;
    };
  } bee_t;

  if (!SEGENV.allocateData(sizeof(bee_t)*MAX_BEES)) FX_FALLBACK_STATIC; //allocation failed
  bee_t *bee = reinterpret_cast<bee_t*>(SEGENV.data);

  if (SEGENV.call == 0) {
    prng.setSeed(strip.now);
    for (size_t i = 0; i < n; i++) {
      bee[i].posX = prng.random8(0, cols);
      bee[i].posY = prng.random8(0, rows);
      bee[i].aimed(cols, rows);
    }
  }

  if (strip.now > SEGENV.step) {
    SEGENV.step = strip.now + (FRAMETIME * 16 / ((SEGMENT.speed>>4)+1));
    SEGMENT.fadeToBlackBy(32 + ((SEGMENT.check1*SEGMENT.intensity) / 25));
    SEGMENT.blur(SEGMENT.intensity / (2 + SEGMENT.check1 * 9), SEGMENT.check1);
    for (size_t i = 0; i < n; i++) {
      uint32_t flowerCcolor = SEGMENT.color_from_palette(bee[i].hue, false, true, 255);
      SEGMENT.addPixelColorXY(bee[i].aimX + 1, bee[i].aimY, flowerCcolor);
      SEGMENT.addPixelColorXY(bee[i].aimX, bee[i].aimY + 1, flowerCcolor);
      SEGMENT.addPixelColorXY(bee[i].aimX - 1, bee[i].aimY, flowerCcolor);
      SEGMENT.addPixelColorXY(bee[i].aimX, bee[i].aimY - 1, flowerCcolor);
      if (bee[i].posX != bee[i].aimX || bee[i].posY != bee[i].aimY) {
        SEGMENT.setPixelColorXY(bee[i].posX, bee[i].posY, CRGB(CHSV(bee[i].hue, 60, 255)));
        int error2 = bee[i].error * 2;
        if (error2 > -bee[i].deltaY) {
          bee[i].error -= bee[i].deltaY;
          bee[i].posX += bee[i].signX;
        }
        if (error2 < bee[i].deltaX) {
          bee[i].error += bee[i].deltaX;
          bee[i].posY += bee[i].signY;
        }
      } else {
        bee[i].aimed(cols, rows);
      }
    }
  }
}
static const char _data_FX_MODE_2DCRAZYBEES[] PROGMEM = "Crazy Bees@!,Blur,,,,Smear;;!;2;pal=11,ix=0";
#undef MAX_BEES

#ifdef WLED_PS_DONT_REPLACE_2D_FX
/////////////////////////
//     2D Ghost Rider  //
/////////////////////////
//// Ghost Rider by stepko (c)2021 [https://editor.soulmatelights.com/gallery/716-ghost-rider], adapted by Blaz Kristan (AKA blazoncek)
#define LIGHTERS_AM 64  // max lighters (adequate for 32x32 matrix)
void mode_2Dghostrider(void) {
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;

  typedef struct Lighter {
    int16_t  gPosX;
    int16_t  gPosY;
    uint16_t gAngle;
    int8_t   angleSpeed;
    uint16_t lightersPosX[LIGHTERS_AM];
    uint16_t lightersPosY[LIGHTERS_AM];
    uint16_t Angle[LIGHTERS_AM];
    uint16_t time[LIGHTERS_AM];
    bool     reg[LIGHTERS_AM];
    int8_t   Vspeed;
  } lighter_t;

  if (!SEGENV.allocateData(sizeof(lighter_t))) FX_FALLBACK_STATIC; //allocation failed
  lighter_t *lighter = reinterpret_cast<lighter_t*>(SEGENV.data);

  const size_t maxLighters = min(cols + rows, LIGHTERS_AM);

  if (SEGENV.aux0 != cols || SEGENV.aux1 != rows) {
    SEGENV.aux0 = cols;
    SEGENV.aux1 = rows;
    lighter->angleSpeed = hw_random8(0,20) - 10;
    lighter->gAngle = hw_random16();
    lighter->Vspeed = 5;
    lighter->gPosX = (cols/2) * 10;
    lighter->gPosY = (rows/2) * 10;
    for (size_t i = 0; i < maxLighters; i++) {
      lighter->lightersPosX[i] = lighter->gPosX;
      lighter->lightersPosY[i] = lighter->gPosY + i;
      lighter->time[i] = i * 2;
      lighter->reg[i] = false;
    }
  }

  if (strip.now > SEGENV.step) {
    SEGENV.step = strip.now + 1024 / (cols+rows);

    SEGMENT.fadeToBlackBy((SEGMENT.speed>>2)+64);

    CRGB color = CRGB::White;
    SEGMENT.wu_pixel(lighter->gPosX * 256 / 10, lighter->gPosY * 256 / 10, color);

    lighter->gPosX += lighter->Vspeed * sin_t(radians(lighter->gAngle));
    lighter->gPosY += lighter->Vspeed * cos_t(radians(lighter->gAngle));
    lighter->gAngle += lighter->angleSpeed;
    if (lighter->gPosX < 0)               lighter->gPosX = (cols - 1) * 10;
    if (lighter->gPosX > (cols - 1) * 10) lighter->gPosX = 0;
    if (lighter->gPosY < 0)               lighter->gPosY = (rows - 1) * 10;
    if (lighter->gPosY > (rows - 1) * 10) lighter->gPosY = 0;
    for (size_t i = 0; i < maxLighters; i++) {
      lighter->time[i] += hw_random8(5, 20);
      if (lighter->time[i] >= 255 ||
        (lighter->lightersPosX[i] <= 0) ||
          (lighter->lightersPosX[i] >= (cols - 1) * 10) ||
          (lighter->lightersPosY[i] <= 0) ||
          (lighter->lightersPosY[i] >= (rows - 1) * 10)) {
        lighter->reg[i] = true;
      }
      if (lighter->reg[i]) {
        lighter->lightersPosY[i] = lighter->gPosY;
        lighter->lightersPosX[i] = lighter->gPosX;
        lighter->Angle[i] = lighter->gAngle + ((int)hw_random8(20) - 10);
        lighter->time[i] = 0;
        lighter->reg[i] = false;
      } else {
        lighter->lightersPosX[i] += -7 * sin_t(radians(lighter->Angle[i]));
        lighter->lightersPosY[i] += -7 * cos_t(radians(lighter->Angle[i]));
      }
      SEGMENT.wu_pixel(lighter->lightersPosX[i] * 256 / 10, lighter->lightersPosY[i] * 256 / 10, ColorFromPalette(SEGPALETTE, (256 - lighter->time[i])));
    }
    SEGMENT.blur(SEGMENT.intensity>>3);
  }
}
static const char _data_FX_MODE_2DGHOSTRIDER[] PROGMEM = "Ghost Rider@Fade rate,Blur;;!;2";
#undef LIGHTERS_AM

////////////////////////////
//     2D Floating Blobs  //
////////////////////////////
//// Floating Blobs by stepko (c)2021 [https://editor.soulmatelights.com/gallery/573-blobs], adapted by Blaz Kristan (AKA blazoncek)
#define MAX_BLOBS 8
void mode_2Dfloatingblobs(void) {
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;

  typedef struct Blob {
    float x[MAX_BLOBS], y[MAX_BLOBS];
    float sX[MAX_BLOBS], sY[MAX_BLOBS]; // speed
    float r[MAX_BLOBS];
    bool grow[MAX_BLOBS];
    byte color[MAX_BLOBS];
  } blob_t;

  size_t Amount = (SEGMENT.intensity>>5) + 1; // NOTE: be sure to update MAX_BLOBS if you change this

  if (!SEGENV.allocateData(sizeof(blob_t))) FX_FALLBACK_STATIC; //allocation failed
  blob_t *blob = reinterpret_cast<blob_t*>(SEGENV.data);

  if (SEGENV.aux0 != cols || SEGENV.aux1 != rows) {
    SEGENV.aux0 = cols; // re-initialise if virtual size changes
    SEGENV.aux1 = rows;
    //SEGMENT.fill(BLACK);
    for (size_t i = 0; i < MAX_BLOBS; i++) {
      blob->r[i]  = hw_random8(1, cols>8 ? (cols/4) : 2);
      blob->sX[i] = (float) hw_random8(3, cols) / (float)(256 - SEGMENT.speed); // speed x
      blob->sY[i] = (float) hw_random8(3, rows) / (float)(256 - SEGMENT.speed); // speed y
      blob->x[i]  = hw_random8(0, cols-1);
      blob->y[i]  = hw_random8(0, rows-1);
      blob->color[i] = hw_random8();
      blob->grow[i]  = (blob->r[i] < 1.f);
      if (blob->sX[i] == 0) blob->sX[i] = 1;
      if (blob->sY[i] == 0) blob->sY[i] = 1;
    }
  }

  SEGMENT.fadeToBlackBy((SEGMENT.custom2>>3)+1);

  // Bounce balls around
  for (size_t i = 0; i < Amount; i++) {
    if (SEGENV.step < strip.now) blob->color[i] += 4; // slowly change color
    // change radius if needed
    if (blob->grow[i]) {
      // enlarge radius until it is >= 4
      blob->r[i] += (fabsf(blob->sX[i]) > fabsf(blob->sY[i]) ? fabsf(blob->sX[i]) : fabsf(blob->sY[i])) * 0.05f;
      if (blob->r[i] >= MIN(cols/4.f,2.f)) {
        blob->grow[i] = false;
      }
    } else {
      // reduce radius until it is < 1
      blob->r[i] -= (fabsf(blob->sX[i]) > fabsf(blob->sY[i]) ? fabsf(blob->sX[i]) : fabsf(blob->sY[i])) * 0.05f;
      if (blob->r[i] < 1.f) {
        blob->grow[i] = true;
      }
    }
    uint32_t c = SEGMENT.color_from_palette(blob->color[i], false, false, 0);
    if (blob->r[i] > 1.f) SEGMENT.fillCircle(roundf(blob->x[i]), roundf(blob->y[i]), roundf(blob->r[i]), c);
    else                  SEGMENT.setPixelColorXY((int)roundf(blob->x[i]), (int)roundf(blob->y[i]), c);
    // move x
    if (blob->x[i] + blob->r[i] >= cols - 1) blob->x[i] += (blob->sX[i] * ((cols - 1 - blob->x[i]) / blob->r[i] + 0.005f));
    else if (blob->x[i] - blob->r[i] <= 0)   blob->x[i] += (blob->sX[i] * (blob->x[i] / blob->r[i] + 0.005f));
    else                                     blob->x[i] += blob->sX[i];
    // move y
    if (blob->y[i] + blob->r[i] >= rows - 1) blob->y[i] += (blob->sY[i] * ((rows - 1 - blob->y[i]) / blob->r[i] + 0.005f));
    else if (blob->y[i] - blob->r[i] <= 0)   blob->y[i] += (blob->sY[i] * (blob->y[i] / blob->r[i] + 0.005f));
    else                                     blob->y[i] += blob->sY[i];
    // bounce x
    if (blob->x[i] < 0.01f) {
      blob->sX[i] = (float)hw_random8(3, cols) / (256 - SEGMENT.speed);
      blob->x[i]  = 0.01f;
    } else if (blob->x[i] > (float)cols - 1.01f) {
      blob->sX[i] = (float)hw_random8(3, cols) / (256 - SEGMENT.speed);
      blob->sX[i] = -blob->sX[i];
      blob->x[i]  = (float)cols - 1.01f;
    }
    // bounce y
    if (blob->y[i] < 0.01f) {
      blob->sY[i] = (float)hw_random8(3, rows) / (256 - SEGMENT.speed);
      blob->y[i]  = 0.01f;
    } else if (blob->y[i] > (float)rows - 1.01f) {
      blob->sY[i] = (float)hw_random8(3, rows) / (256 - SEGMENT.speed);
      blob->sY[i] = -blob->sY[i];
      blob->y[i]  = (float)rows - 1.01f;
    }
  }
  SEGMENT.blur(SEGMENT.custom1>>2);

  if (SEGENV.step < strip.now) SEGENV.step = strip.now + 2000; // change colors every 2 seconds
}
static const char _data_FX_MODE_2DBLOBS[] PROGMEM = "Blobs@!,# blobs,Blur,Trail;!;!;2;c1=8";
#undef MAX_BLOBS
#endif // WLED_PS_DONT_REPLACE_2D_FX

////////////////////////////
//     2D Scrolling text  //
////////////////////////////
void mode_2Dscrollingtext(void) {
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up
  FontManager fontManager(&SEGMENT);
  const int cols = SEG_W;
  const int rows = SEG_H;

  // generate time/date if there are any # tokens or no segment name set
  char text[WLED_MAX_SEGNAME_LEN+1] = {'\0'};
  size_t result_pos = 0;
  char sec[5];
  int  AmPmHour = hour(localTime);
  bool isitAM = true;
  if (useAMPM) {
    if (AmPmHour > 11) { AmPmHour -= 12; isitAM = false; }
    if (AmPmHour == 0) { AmPmHour  = 12; }
    sprintf_P(sec, PSTR(" %2s"), (isitAM ? "AM" : "PM"));
  } else {
    sprintf_P(sec, PSTR(":%02d"), second(localTime));
  }

  // prepare text string from segment name
  size_t len = 0;
  if (SEGMENT.name) len = strlen(SEGMENT.name); // note: SEGMENT.name is limited to WLED_MAX_SEGNAME_LEN
  if (len == 0) {
    // fallback if empty segment name: display date and time "#MON #DD #YYYY #TIME"
    sprintf_P(text, PSTR("%s %d, %d %d:%02d%s"), monthShortStr(month(localTime)), day(localTime), year(localTime), AmPmHour, minute(localTime), sec);
    fontManager.cacheNumbers(true); // cache all numbers when using clock to avoid frequent re-caching
  } else {
    size_t i = 0;
    while (i < len) {
      if (SEGMENT.name[i] == '#') {
        char token[7]; // copy up to 6 chars + null terminator
        bool zero = false; // a 0 suffix means display leading zeros
        size_t j = 0;
        while (j < 6 && i + j < len) {
          token[j] = std::toupper(SEGMENT.name[i + j]);
          if(token[j] == '0')
            zero = true; // 0 suffix found. Note: there is an edge case where a '0' could be part of a trailing text and not the token, handling it is not worth the effort
          j++;
        }
        token[j] = '\0';
        int advance = 5; // number of chars to advance in 'text' after processing the token

        // Process token
        char temp[32];
        if      (!strncmp_P(token,PSTR("#DATE"),5))  sprintf_P(temp, zero?PSTR("%02d.%02d.%04d"):PSTR("%d.%d.%d"),   day(localTime),   month(localTime),  year(localTime));
        else if (!strncmp_P(token,PSTR("#DDMM"),5))  sprintf_P(temp, zero?PSTR("%02d.%02d")     :PSTR("%d.%d"),      day(localTime),   month(localTime));
        else if (!strncmp_P(token,PSTR("#MMDD"),5))  sprintf_P(temp, zero?PSTR("%02d/%02d")     :PSTR("%d/%d"),      month(localTime), day(localTime));
        else if (!strncmp_P(token,PSTR("#TIME"),5))  sprintf_P(temp, zero?PSTR("%02d:%02d%s")   :PSTR("%2d:%02d%s"), AmPmHour,         minute(localTime), sec);
        else if (!strncmp_P(token,PSTR("#HHMM"),5))  sprintf_P(temp, zero?PSTR("%02d:%02d")     :PSTR("%d:%02d"),    AmPmHour,         minute(localTime));
        else if (!strncmp_P(token,PSTR("#YYYY"),5))  sprintf_P(temp,          PSTR("%04d")                 ,         year(localTime));
        else if (!strncmp_P(token,PSTR("#MONL"),5))  sprintf  (temp,          ("%s")                       ,         monthStr(month(localTime)));
        else if (!strncmp_P(token,PSTR("#DDDD"),5))  sprintf  (temp,          ("%s")                       ,         dayStr(weekday(localTime)));
        else if (!strncmp_P(token,PSTR("#YY"),3))  { sprintf  (temp,          ("%02d")                     ,         year(localTime)%100); advance = 3; }
        else if (!strncmp_P(token,PSTR("#HH"),3))  { sprintf  (temp, zero?    ("%02d")          :    ("%d"),         AmPmHour); advance = 3; }
        else if (!strncmp_P(token,PSTR("#MM"),3))  { sprintf  (temp, zero?    ("%02d")          :    ("%d"),         minute(localTime)); advance = 3; }
        else if (!strncmp_P(token,PSTR("#SS"),3))  { sprintf  (temp, zero?    ("%02d")          :    ("%d"),         second(localTime)); advance = 3; }
        else if (!strncmp_P(token,PSTR("#MON"),4)) { sprintf  (temp,          ("%s")                       ,         monthShortStr(month(localTime))); advance = 4; }
        else if (!strncmp_P(token,PSTR("#MO"),3))  { sprintf  (temp, zero?    ("%02d")          :    ("%d"),         month(localTime)); advance = 3; }
        else if (!strncmp_P(token,PSTR("#DAY"),4)) { sprintf  (temp,          ("%s")                       ,         dayShortStr(weekday(localTime))); advance = 4; }
        else if (!strncmp_P(token,PSTR("#DD"),3))  { sprintf  (temp, zero?    ("%02d")          :    ("%d"),         day(localTime)); advance = 3; }
        else { temp[0] = '#'; temp[1] = '\0'; zero = false; advance = 1; } // Unknown token, just copy the #

        if(zero) advance++; // skip the '0' suffix
        size_t temp_len = strlen(temp);
        if (result_pos + temp_len < WLED_MAX_SEGNAME_LEN) {
          strcpy(text + result_pos, temp);
          result_pos += temp_len;
        }
        fontManager.cacheNumbers(true); // cache all numbers when using clocks to avoid frequent re-caching
        i += advance;
      }
      else {
        if (result_pos < WLED_MAX_SEGNAME_LEN) {
          text[result_pos++] = SEGMENT.name[i++]; // no token, just copy char
        } else
          break; // buffer full
      }
    }
  }

  // Font selection
  bool useCustomFont = SEGMENT.check2;
  uint8_t fontNum = map(SEGMENT.custom2, 0, 255, 0, 4);

  // letters orientation: -2/+2 = upside down, -1 = 90° clockwise, 0 = normal, 1 = 90° counterclockwise
  const int8_t rotate = map(SEGMENT.custom3, 0, 31, -2, 2);
  const bool isRotated = (rotate == 1 || rotate == -1); // +/- 90° rotated, swap width and height for calculations

  // Load the font
  if (!fontManager.loadFont(fontNum, text, useCustomFont)) return; // note: FontManageraccess can lead to crashes if font loading fails due to low heap

  // Get font dimensions
  uint8_t fontHeight = fontManager.getFontHeight();
  uint8_t fontWidth = fontManager.getFontWidth(); // for fonts with variable width, this is the max letter width
  uint8_t letterSpacing = isRotated ? 1 : fontManager.getFontSpacing(); // when rotated use spacing of 1, otherwise use font defined spacing

  // Calculate total text width
  int totalTextWidth = 0;
  int idx = 0;
  const int numberOfChars = utf8_strlen(text);

  for (int c = 0; c < numberOfChars; c++) {
    uint8_t charLen;
    uint32_t unicode = utf8_decode(&text[idx], &charLen);
    idx += charLen;

    if (isRotated) {
      totalTextWidth += fontHeight + letterSpacing; // use height when rotated, spacing of 1
    } else {
      totalTextWidth += fontManager.getGlyphWidth(unicode) + letterSpacing;
    }
  }
  totalTextWidth -= letterSpacing; // remove spacing after last character

  // y-offset calculation
  int yoffset = map(SEGMENT.intensity, 0, 255, -rows / 2, rows / 2);

  if (totalTextWidth <= cols) {
    // if text fits matrix width, scroll vertically
    int speed = map(SEGMENT.speed, 0, 255, 5000, 1000);
    int frac = strip.now % speed + 1;
    if (SEGMENT.intensity == 255) {
      yoffset = (2 * frac * rows)/speed - rows;
    } else if (SEGMENT.intensity == 0) {
      yoffset = rows - (2 * frac * rows)/speed;
    }
  }

  // scroll step (AUX0 is current scrolling offset)
  if (SEGENV.step < strip.now) {
    if (totalTextWidth > cols) {
      if (SEGMENT.check3) { // reverse direction
        if (SEGENV.aux0 == 0) SEGENV.aux0 = totalTextWidth + cols - 1;
        else --SEGENV.aux0;
      } else {
        ++SEGENV.aux0 %= totalTextWidth + cols;
      }
    } else {
      SEGENV.aux0 = (cols + totalTextWidth) / 2; // text fits, position it at the center
    }
    ++SEGENV.aux1 &= 0xFF; // color shift
    SEGENV.step = strip.now + map(SEGMENT.speed, 0, 255, 250, 50);
  }

  SEGMENT.fade_out(255 - (SEGMENT.custom1>>4));  // trail
  uint32_t col1 = SEGMENT.color_from_palette(SEGENV.aux1, false, PALETTE_SOLID_WRAP, 0);
  uint32_t col2 = BLACK;

  // if gradient is selected and palette is default (0) drawCharacter() uses gradient from SEGCOLOR(0) to SEGCOLOR(2)
  // otherwise col2 == BLACK means use currently selected palette for gradient
  // if gradient is not selected set both colors the same
  if (SEGMENT.check1) { // use gradient
    if (SEGMENT.palette == 0) { // use colors for gradient
      col1 = SEGCOLOR(0);
      col2 = SEGCOLOR(2);
    }
  } else col2 = col1; // force characters to use single color (from palette)

  // Draw characters
  idx = 0;
  int currentXOffset = 0; // offset of current glyph from text start

  for (int c = 0; c < numberOfChars; c++) {
    uint8_t charLen;
    uint32_t unicode = utf8_decode(&text[idx], &charLen);
    idx += charLen;
    int unrotatedWidth = fontManager.getGlyphWidth(unicode);
    int glyphWidth  = isRotated ? fontHeight     : unrotatedWidth;  // use font height for width if 90° rotated
    int glyphHeight = isRotated ? unrotatedWidth : fontHeight;      // use (variable) glyph-width for height if 90° rotated
    int drawX = int(cols) - int(SEGENV.aux0) + currentXOffset;      // aux0 is (scrolling) offset, no offset position is right side boarder (cols)
    if (drawX >= cols) break; // skip if character is off-screen on the right
    int advance = glyphWidth + letterSpacing;

    if (drawX + advance < 0) {
      currentXOffset += advance;
      continue; // Skip if off-screen on the left
    }

    int16_t drawY = yoffset + (rows - glyphHeight) / 2; // center glyph vertically

    fontManager.drawCharacter(unicode, drawX, drawY, col1, col2, rotate);
    currentXOffset += advance;
  }
}
static const char _data_FX_MODE_2DSCROLLTEXT[] PROGMEM = "Scrolling Text@!,Y Offset,Trail,Font size,Rotate,Gradient,Custom Font,Reverse;!,!,Gradient;!;2;ix=128,c1=0,rev=0,mi=0,rY=0,mY=0";


////////////////////////////
//     2D Drift Rose      //
////////////////////////////
//// Drift Rose by stepko (c)2021 [https://editor.soulmatelights.com/gallery/1369-drift-rose-pattern], adapted by Blaz Kristan (AKA blazoncek) improved by @dedehai
void mode_2Ddriftrose(void) {
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;

  const float CX = (cols-cols%2)/2.f - .5f;
  const float CY = (rows-rows%2)/2.f - .5f;
  const float L = min(cols, rows) / 2.f;

  SEGMENT.fadeToBlackBy(32+(SEGMENT.speed>>3));
  for (size_t i = 1; i < 37; i++) {
    float angle = radians(i * 10);
    uint32_t x = (CX + (sin_t(angle) * (beatsin8_t(i, 0, L*2)-L))) * 255.f;
    uint32_t y = (CY + (cos_t(angle) * (beatsin8_t(i, 0, L*2)-L))) * 255.f;
    if(SEGMENT.palette == 0) SEGMENT.wu_pixel(x, y, CHSV(i * 10, 255, 255));
    else SEGMENT.wu_pixel(x, y, ColorFromPalette(SEGPALETTE, i * 10));
  }
  SEGMENT.blur(SEGMENT.intensity >> 4, SEGMENT.check1);
}
static const char _data_FX_MODE_2DDRIFTROSE[] PROGMEM = "Drift Rose@Fade,Blur,,,,Smear;;!;2;pal=11";

/////////////////////////////
//  2D PLASMA ROTOZOOMER   //
/////////////////////////////
// Plasma Rotozoomer by ldirko (c)2020 [https://editor.soulmatelights.com/gallery/457-plasma-rotozoomer], adapted for WLED by Blaz Kristan (AKA blazoncek)
void mode_2Dplasmarotozoom() {
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;

  unsigned dataSize = SEGMENT.length() + sizeof(float);
  if (!SEGENV.allocateData(dataSize)) FX_FALLBACK_STATIC; //allocation failed
  float *a = reinterpret_cast<float*>(SEGENV.data);
  byte *plasma = reinterpret_cast<byte*>(SEGENV.data+sizeof(float));

  unsigned ms = strip.now/15;  

  // plasma
  for (int j = 0; j < rows; j++) {
    int index = j*cols;
    for (int i = 0; i < cols; i++) {
      if (SEGMENT.check1) plasma[index+i] = (i * 4 ^ j * 4) + ms / 6;
      else                plasma[index+i] = inoise8(i * 40, j * 40, ms);
    }
  }

  // rotozoom
  float f       = (sin_t(*a/2)+((128-SEGMENT.intensity)/128.0f)+1.1f)/1.5f;  // scale factor
  float kosinus = cos_t(*a) * f;
  float sinus   = sin_t(*a) * f;
  for (int i = 0; i < cols; i++) {
    float u1 = i * kosinus;
    float v1 = i * sinus;
    for (int j = 0; j < rows; j++) {
        byte u = abs8(u1 - j * sinus) % cols;
        byte v = abs8(v1 + j * kosinus) % rows;
        SEGMENT.setPixelColorXY(i, j, SEGMENT.color_from_palette(plasma[v*cols+u], false, PALETTE_SOLID_WRAP, 255));
    }
  }
  *a -= 0.03f + float(SEGENV.speed-128)*0.0002f;  // rotation speed
  if(*a < -6283.18530718f) *a += 6283.18530718f; // 1000*2*PI, protect sin/cos from very large input float values (will give wrong results)
}
static const char _data_FX_MODE_2DPLASMAROTOZOOM[] PROGMEM = "Rotozoomer@!,Scale,,,,Alt;;!;2;pal=54";

#endif // WLED_DISABLE_2D


///////////////////////////////////////////////////////////////////////////////
/********************     audio enhanced routines     ************************/
///////////////////////////////////////////////////////////////////////////////


/////////////////////////////////
//     * Ripple Peak           //
/////////////////////////////////
void mode_ripplepeak(void) {                // * Ripple peak. By Andrew Tuline.
                                                          // This currently has no controls.
  #define MAXSTEPS 16                                     // Case statement wouldn't allow a variable.

  unsigned maxRipples = 16;
  unsigned dataSize = sizeof(Ripple) * maxRipples;
  if (!SEGENV.allocateData(dataSize)) FX_FALLBACK_STATIC; //allocation failed
  Ripple* ripples = reinterpret_cast<Ripple*>(SEGENV.data);

  um_data_t *um_data = getAudioData();
  uint8_t samplePeak    = *(uint8_t*)um_data->u_data[3];
  #ifdef ESP32
  float   FFT_MajorPeak = *(float*)  um_data->u_data[4];
  #endif
  uint8_t *maxVol       =  (uint8_t*)um_data->u_data[6];
  uint8_t *binNum       =  (uint8_t*)um_data->u_data[7];

  // printUmData();

  if (SEGENV.call == 0) {
    SEGMENT.custom1 = *binNum;
    SEGMENT.custom2 = *maxVol * 2;
  }

  *binNum = SEGMENT.custom1;                              // Select a bin.
  *maxVol = SEGMENT.custom2 / 2;                          // Our volume comparator.

  SEGMENT.fade_out(240);                                  // Lower frame rate means less effective fading than FastLED
  SEGMENT.fade_out(240);

  for (int i = 0; i < SEGMENT.intensity/16; i++) {   // Limit the number of ripples.
    if (samplePeak) ripples[i].state = 255;

    switch (ripples[i].state) {
      case 254:     // Inactive mode
        break;

      case 255:                                           // Initialize ripple variables.
        ripples[i].pos = hw_random16(SEGLEN);
        #ifdef ESP32
          if (FFT_MajorPeak > 1)                          // log10(0) is "forbidden" (throws exception)
          ripples[i].color = (int)(log10f(FFT_MajorPeak)*128);
          else ripples[i].color = 0;
        #else
          ripples[i].color = hw_random8();
        #endif
        ripples[i].state = 0;
        break;

      case 0:
        SEGMENT.setPixelColor(ripples[i].pos, SEGMENT.color_from_palette(ripples[i].color, false, PALETTE_SOLID_WRAP, 0));
        ripples[i].state++;
        break;

      case MAXSTEPS:                                      // At the end of the ripples. 254 is an inactive mode.
        ripples[i].state = 254;
        break;

      default:                                            // Middle of the ripples.
        SEGMENT.setPixelColor((ripples[i].pos + ripples[i].state + SEGLEN) % SEGLEN, color_blend(SEGCOLOR(1), SEGMENT.color_from_palette(ripples[i].color, false, PALETTE_SOLID_WRAP, 0), uint8_t(2*255/ripples[i].state)));
        SEGMENT.setPixelColor((ripples[i].pos - ripples[i].state + SEGLEN) % SEGLEN, color_blend(SEGCOLOR(1), SEGMENT.color_from_palette(ripples[i].color, false, PALETTE_SOLID_WRAP, 0), uint8_t(2*255/ripples[i].state)));
        ripples[i].state++;                               // Next step.
        break;
    } // switch step
  } // for i
} // mode_ripplepeak()
static const char _data_FX_MODE_RIPPLEPEAK[] PROGMEM = "Ripple Peak@Fade rate,Max # of ripples,Select bin,Volume (min);!,!;!;1v;c2=0,m12=0,si=0"; // Pixel, Beatsin


#ifndef WLED_DISABLE_2D
/////////////////////////
//    * 2D Swirl       //
/////////////////////////
// By: Mark Kriegsman https://gist.github.com/kriegsman/5adca44e14ad025e6d3b , modified by Andrew Tuline
void mode_2DSwirl(void) {
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;

  if (SEGENV.call == 0) {
    SEGMENT.fill(BLACK);
  }

  const uint8_t borderWidth = 2;

  SEGMENT.blur(SEGMENT.custom1);

  int  i = beatsin8_t( 27*SEGMENT.speed/255, borderWidth, cols - borderWidth);
  int  j = beatsin8_t( 41*SEGMENT.speed/255, borderWidth, rows - borderWidth);
  int ni = (cols - 1) - i;
  int nj = (cols - 1) - j;

  um_data_t *um_data = getAudioData();
  float volumeSmth  = *(float*)   um_data->u_data[0]; //ewowi: use instead of sampleAvg???
  int   volumeRaw   = *(int16_t*) um_data->u_data[1];

  SEGMENT.addPixelColorXY( i, j, ColorFromPalette(SEGPALETTE, (strip.now / 11 + volumeSmth*4), volumeRaw * SEGMENT.intensity / 64, LINEARBLEND)); //CHSV( ms / 11, 200, 255);
  SEGMENT.addPixelColorXY( j, i, ColorFromPalette(SEGPALETTE, (strip.now / 13 + volumeSmth*4), volumeRaw * SEGMENT.intensity / 64, LINEARBLEND)); //CHSV( ms / 13, 200, 255);
  SEGMENT.addPixelColorXY(ni,nj, ColorFromPalette(SEGPALETTE, (strip.now / 17 + volumeSmth*4), volumeRaw * SEGMENT.intensity / 64, LINEARBLEND)); //CHSV( ms / 17, 200, 255);
  SEGMENT.addPixelColorXY(nj,ni, ColorFromPalette(SEGPALETTE, (strip.now / 29 + volumeSmth*4), volumeRaw * SEGMENT.intensity / 64, LINEARBLEND)); //CHSV( ms / 29, 200, 255);
  SEGMENT.addPixelColorXY( i,nj, ColorFromPalette(SEGPALETTE, (strip.now / 37 + volumeSmth*4), volumeRaw * SEGMENT.intensity / 64, LINEARBLEND)); //CHSV( ms / 37, 200, 255);
  SEGMENT.addPixelColorXY(ni, j, ColorFromPalette(SEGPALETTE, (strip.now / 41 + volumeSmth*4), volumeRaw * SEGMENT.intensity / 64, LINEARBLEND)); //CHSV( ms / 41, 200, 255);
} // mode_2DSwirl()
static const char _data_FX_MODE_2DSWIRL[] PROGMEM = "Swirl@!,Sensitivity,Blur;,Bg Swirl;!;2v;ix=64,si=0"; // Beatsin // TODO: color 1 unused?


/////////////////////////
//    * 2D Waverly     //
/////////////////////////
// By: Stepko, https://editor.soulmatelights.com/gallery/652-wave , modified by Andrew Tuline
void mode_2DWaverly(void) {
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;

  um_data_t *um_data = getAudioData();
  float   volumeSmth  = *(float*)   um_data->u_data[0];

  SEGMENT.fadeToBlackBy(SEGMENT.speed);

  long t = strip.now / 2;
  for (int i = 0; i < cols; i++) {
    unsigned thisVal = (1 + SEGMENT.intensity/64) * perlin8(i * 45 , t , t)/2;
    // use audio if available
    if (um_data) {
      thisVal /= 32; // reduce intensity of perlin8()
      thisVal *= volumeSmth;
    }
    int thisMax = map(thisVal, 0, 512, 0, rows);

    for (int j = 0; j < thisMax; j++) {
      SEGMENT.addPixelColorXY(i, j, ColorFromPalette(SEGPALETTE, map(j, 0, thisMax, 250, 0), 255, LINEARBLEND));
      SEGMENT.addPixelColorXY((cols - 1) - i, (rows - 1) - j, ColorFromPalette(SEGPALETTE, map(j, 0, thisMax, 250, 0), 255, LINEARBLEND));
    }
  }
  if (SEGMENT.check3) SEGMENT.blur(16, cols*rows < 100);
} // mode_2DWaverly()
static const char _data_FX_MODE_2DWAVERLY[] PROGMEM = "Waverly@Amplification,Sensitivity,,,,,Blur;;!;2v;ix=64,si=0"; // Beatsin

#endif // WLED_DISABLE_2D

// Gravity struct requited for GRAV* effects
typedef struct Gravity {
  int    topLED;
  int    gravityCounter;
} gravity;

///////////////////////
//   * GRAVCENTER    //
///////////////////////
// Gravcenter effects By Andrew Tuline.
// Gravcenter base function for Gravcenter (0), Gravcentric (1), Gravimeter (2), Gravfreq (3) (merged by @dedehai)

void mode_gravcenter_base(unsigned mode) {
  if (SEGLEN == 1) FX_FALLBACK_STATIC;

  const unsigned dataSize = sizeof(gravity);
  if (!SEGENV.allocateData(dataSize)) FX_FALLBACK_STATIC; //allocation failed
  Gravity* gravcen = reinterpret_cast<Gravity*>(SEGENV.data);

  um_data_t *um_data = getAudioData();
  float   volumeSmth  = *(float*)  um_data->u_data[0];

  if(mode == 1) SEGMENT.fade_out(253);  // //Gravcentric
  else if(mode == 2) SEGMENT.fade_out(249);  // Gravimeter
  else if(mode == 3) SEGMENT.fade_out(250);  // Gravfreq
  else SEGMENT.fade_out(251);  // Gravcenter

  float mySampleAvg;
  int tempsamp;
  float segmentSampleAvg = volumeSmth * (float)SEGMENT.intensity / 255.0f;

  if(mode == 2) { //Gravimeter
    segmentSampleAvg *= 0.25; // divide by 4, to compensate for later "sensitivity" upscaling
    mySampleAvg = mapf(segmentSampleAvg*2.0, 0, 64, 0, (SEGLEN-1)); // map to pixels availeable in current segment
    tempsamp = constrain(mySampleAvg,0,SEGLEN-1);       // Keep the sample from overflowing.
  }
  else { // Gravcenter or Gravcentric or Gravfreq
    segmentSampleAvg *= 0.125f; // divide by 8, to compensate for later "sensitivity" upscaling
    mySampleAvg = mapf(segmentSampleAvg*2.0, 0.0f, 32.0f, 0.0f, (float)SEGLEN/2.0f); // map to pixels availeable in current segment
    tempsamp = constrain(mySampleAvg, 0, SEGLEN/2);     // Keep the sample from overflowing.
  }

  uint8_t gravity = 8 - SEGMENT.speed/32;
  int offset = 1;
  if(mode == 2) offset = 0;  // Gravimeter
  if (tempsamp >= gravcen->topLED + offset) gravcen->topLED = tempsamp-offset;
  else if (gravcen->gravityCounter % gravity == 0) gravcen->topLED--;
  
  if(mode == 1) {  //Gravcentric
    for (int i=0; i<tempsamp; i++) {
      uint8_t index = segmentSampleAvg*24+strip.now/200;
      SEGMENT.setPixelColor(i+SEGLEN/2, SEGMENT.color_from_palette(index, false, PALETTE_SOLID_WRAP, 0));
      SEGMENT.setPixelColor(SEGLEN/2-1-i, SEGMENT.color_from_palette(index, false, PALETTE_SOLID_WRAP, 0));
    }
    if (gravcen->topLED >= 0) {
      SEGMENT.setPixelColor(gravcen->topLED+SEGLEN/2, CRGB::Gray);
      SEGMENT.setPixelColor(SEGLEN/2-1-gravcen->topLED, CRGB::Gray);
    }
  }
  else if(mode == 2) { //Gravimeter
    for (int i=0; i<tempsamp; i++) {
      uint8_t index = perlin8(i*segmentSampleAvg+strip.now, 5000+i*segmentSampleAvg);
      SEGMENT.setPixelColor(i, color_blend(SEGCOLOR(1), SEGMENT.color_from_palette(index, false, PALETTE_SOLID_WRAP, 0), uint8_t(segmentSampleAvg*8)));
    }
    if (gravcen->topLED > 0) {
      SEGMENT.setPixelColor(gravcen->topLED, SEGMENT.color_from_palette(strip.now, false, PALETTE_SOLID_WRAP, 0));
    }
  }
  else if(mode == 3) { //Gravfreq
    for (int i=0; i<tempsamp; i++) {
      float   FFT_MajorPeak = *(float*)um_data->u_data[4]; // used in mode 3: Gravfreq
      if (FFT_MajorPeak < 1) FFT_MajorPeak = 1;
      uint8_t index = (log10f(FFT_MajorPeak) - (MAX_FREQ_LOG10 - 1.78f)) * 255;
      SEGMENT.setPixelColor(i+SEGLEN/2, SEGMENT.color_from_palette(index, false, PALETTE_SOLID_WRAP, 0));
      SEGMENT.setPixelColor(SEGLEN/2-i-1, SEGMENT.color_from_palette(index, false, PALETTE_SOLID_WRAP, 0));
    }
    if (gravcen->topLED >= 0) {
      SEGMENT.setPixelColor(gravcen->topLED+SEGLEN/2, CRGB::Gray);
      SEGMENT.setPixelColor(SEGLEN/2-1-gravcen->topLED, CRGB::Gray);
    }
  }
  else { //Gravcenter
    for (int i=0; i<tempsamp; i++) {
      uint8_t index = perlin8(i*segmentSampleAvg+strip.now, 5000+i*segmentSampleAvg);
      SEGMENT.setPixelColor(i+SEGLEN/2, color_blend(SEGCOLOR(1), SEGMENT.color_from_palette(index, false, PALETTE_SOLID_WRAP, 0), uint8_t(segmentSampleAvg*8)));
      SEGMENT.setPixelColor(SEGLEN/2-i-1, color_blend(SEGCOLOR(1), SEGMENT.color_from_palette(index, false, PALETTE_SOLID_WRAP, 0), uint8_t(segmentSampleAvg*8)));
    }
    if (gravcen->topLED >= 0) {
      SEGMENT.setPixelColor(gravcen->topLED+SEGLEN/2, SEGMENT.color_from_palette(strip.now, false, PALETTE_SOLID_WRAP, 0));
      SEGMENT.setPixelColor(SEGLEN/2-1-gravcen->topLED, SEGMENT.color_from_palette(strip.now, false, PALETTE_SOLID_WRAP, 0));
    }
  } 
  gravcen->gravityCounter = (gravcen->gravityCounter + 1) % gravity;
}

void mode_gravcenter(void) {                // Gravcenter. By Andrew Tuline.
  mode_gravcenter_base(0);
}
static const char _data_FX_MODE_GRAVCENTER[] PROGMEM = "Gravcenter@Rate of fall,Sensitivity;!,!;!;1v;ix=128,m12=2,si=0"; // Circle, Beatsin

///////////////////////
//   * GRAVCENTRIC   //
///////////////////////
void mode_gravcentric(void) {               // Gravcentric. By Andrew Tuline.
  mode_gravcenter_base(1);
}
static const char _data_FX_MODE_GRAVCENTRIC[] PROGMEM = "Gravcentric@Rate of fall,Sensitivity;!,!;!;1v;ix=128,m12=3,si=0"; // Corner, Beatsin


///////////////////////
//   * GRAVIMETER    //
///////////////////////
void mode_gravimeter(void) {                // Gravmeter. By Andrew Tuline.
 mode_gravcenter_base(2);
}
static const char _data_FX_MODE_GRAVIMETER[] PROGMEM = "Gravimeter@Rate of fall,Sensitivity;!,!;!;1v;ix=128,m12=2,si=0"; // Circle, Beatsin


///////////////////////
//    ** Gravfreq    //
///////////////////////
void mode_gravfreq(void) {                  // Gravfreq. By Andrew Tuline.
  mode_gravcenter_base(3);
}
static const char _data_FX_MODE_GRAVFREQ[] PROGMEM = "Gravfreq@Rate of fall,Sensitivity;!,!;!;1f;ix=128,m12=0,si=0"; // Pixels, Beatsin


//////////////////////
//   * JUGGLES      //
//////////////////////
void mode_juggles(void) {                   // Juggles. By Andrew Tuline.
  um_data_t *um_data = getAudioData();
  float   volumeSmth   = *(float*)  um_data->u_data[0];

  SEGMENT.fade_out(224); // 6.25%
  uint8_t my_sampleAgc = fmax(fmin(volumeSmth, 255.0), 0);

  for (size_t i=0; i<SEGMENT.intensity/32+1U; i++) {
    // if SEGLEN equals 1, we will always set color to the first and only pixel, but the effect is still good looking
    SEGMENT.setPixelColor(beatsin16_t(SEGMENT.speed/4+i*2,0,SEGLEN-1), color_blend(SEGCOLOR(1), SEGMENT.color_from_palette(strip.now/4+i*2, false, PALETTE_SOLID_WRAP, 0), my_sampleAgc));
  }
} // mode_juggles()
static const char _data_FX_MODE_JUGGLES[] PROGMEM = "Juggles@!,# of balls;!,!;!;01v;m12=0,si=0"; // Pixels, Beatsin


//////////////////////
//   * MATRIPIX     //
//////////////////////
void mode_matripix(void) {                  // Matripix. By Andrew Tuline.
  // effect can work on single pixels, we just lose the shifting effect
  unsigned dataSize = sizeof(uint32_t) * SEGLEN;
  if (!SEGENV.allocateData(dataSize)) FX_FALLBACK_STATIC; //allocation failed
  uint32_t* pixels = reinterpret_cast<uint32_t*>(SEGENV.data);

  um_data_t *um_data = getAudioData();
  int volumeRaw    = *(int16_t*)um_data->u_data[1];

  if (SEGENV.call == 0) {
    for (unsigned i = 0; i < SEGLEN; i++) pixels[i] = BLACK;   // may not be needed as resetIfRequired() clears buffer
  }

  uint8_t secondHand = micros()/(256-SEGMENT.speed)/500 % 16;
  if(SEGENV.aux0 != secondHand) {
    SEGENV.aux0 = secondHand;

    int pixBri = volumeRaw * SEGMENT.intensity / 64;
    unsigned k = SEGLEN-1;
    // loop will not execute if SEGLEN equals 1
    for (unsigned i = 0; i < k; i++) {
      pixels[i] = pixels[i+1]; // shift left
      SEGMENT.setPixelColor(i, pixels[i]);
    }
    pixels[k] = color_blend(SEGCOLOR(1), SEGMENT.color_from_palette(strip.now, false, PALETTE_SOLID_WRAP, 0), pixBri);
    SEGMENT.setPixelColor(k, pixels[k]);
  }
} // mode_matripix()
static const char _data_FX_MODE_MATRIPIX[] PROGMEM = "Matripix@!,Brightness;!,!;!;1v;ix=64,m12=2,si=1"; //,rev=1,mi=1,rY=1,mY=1 Circle, WeWillRockYou, reverseX


//////////////////////
//   * MIDNOISE     //
//////////////////////
void mode_midnoise(void) {                  // Midnoise. By Andrew Tuline.
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;
// Changing xdist to SEGENV.aux0 and ydist to SEGENV.aux1.

  um_data_t *um_data = getAudioData();
  float   volumeSmth   = *(float*)  um_data->u_data[0];

  SEGMENT.fade_out(SEGMENT.speed);
  SEGMENT.fade_out(SEGMENT.speed);

  float tmpSound2 = volumeSmth * (float)SEGMENT.intensity / 256.0;  // Too sensitive.
  tmpSound2 *= (float)SEGMENT.intensity / 128.0;              // Reduce sensitivity/length.

  unsigned maxLen = mapf(tmpSound2, 0, 127, 0, SEGLEN/2);
  if (maxLen >SEGLEN/2) maxLen = SEGLEN/2;

  for (unsigned i=(SEGLEN/2-maxLen); i<(SEGLEN/2+maxLen); i++) {
    uint8_t index = perlin8(i*volumeSmth+SEGENV.aux0, SEGENV.aux1+i*volumeSmth);  // Get a value from the noise function. I'm using both x and y axis.
    SEGMENT.setPixelColor(i, SEGMENT.color_from_palette(index, false, PALETTE_SOLID_WRAP, 0));
  }

  SEGENV.aux0=SEGENV.aux0+beatsin8_t(5,0,10);
  SEGENV.aux1=SEGENV.aux1+beatsin8_t(4,0,10);
} // mode_midnoise()
static const char _data_FX_MODE_MIDNOISE[] PROGMEM = "Midnoise@Fade rate,Max. length;!,!;!;1v;ix=128,m12=1,si=0"; // Bar, Beatsin


//////////////////////
//   * NOISEFIRE    //
//////////////////////
// I am the god of hellfire. . . Volume (only) reactive fire routine. Oh, look how short this is.
void mode_noisefire(void) {                 // Noisefire. By Andrew Tuline.
  CRGBPalette16 myPal = CRGBPalette16(CHSV(0,255,20),    CHSV(0,255,30),    CHSV(0,255,40), CHSV(0, 255, 44),  // Fire palette definition. Lower value = darker.
                                      CHSV(0, 255, 64), CRGB::Red,        CRGB::Red,     CRGB::Red,
                                      CRGB::DarkOrange, CRGB::DarkOrange, CRGB::Orange,  CRGB::Orange,
                                      CRGB::Yellow,     CRGB::Orange,     CRGB::Yellow,  CRGB::Yellow);

  um_data_t *um_data = getAudioData();
  float   volumeSmth   = *(float*)  um_data->u_data[0];

  if (SEGENV.call == 0) SEGMENT.fill(BLACK);

  for (unsigned i = 0; i < SEGLEN; i++) {
    unsigned index = perlin8(i*SEGMENT.speed/64,strip.now*SEGMENT.speed/64*SEGLEN/255);  // X location is constant, but we move along the Y at the rate of millis(). By Andrew Tuline.
    index = (255 - i*256/SEGLEN) * index/(256-SEGMENT.intensity);                       // Now we need to scale index so that it gets blacker as we get close to one of the ends.
                                                                                        // This is a simple y=mx+b equation that's been scaled. index/128 is another scaling.

    SEGMENT.setPixelColor(i, ColorFromPalette(myPal, index, volumeSmth*2, LINEARBLEND)); // Use my own palette.
  }
} // mode_noisefire()
static const char _data_FX_MODE_NOISEFIRE[] PROGMEM = "Noisefire@!,!;;;01v;m12=2,si=0"; // Circle, Beatsin


///////////////////////
//   * Noisemeter    //
///////////////////////
void mode_noisemeter(void) {                // Noisemeter. By Andrew Tuline.

  um_data_t *um_data = getAudioData();
  float   volumeSmth   = *(float*)  um_data->u_data[0];
  int volumeRaw    = *(int16_t*)um_data->u_data[1];

  //uint8_t fadeRate = map(SEGMENT.speed,0,255,224,255);
  uint8_t fadeRate = map(SEGMENT.speed,0,255,200,254);
  SEGMENT.fade_out(fadeRate);

  float tmpSound2 = volumeRaw * 2.0 * (float)SEGMENT.intensity / 255.0;
  unsigned maxLen = mapf(tmpSound2, 0, 255, 0, SEGLEN); // map to pixels availeable in current segment              // Still a bit too sensitive.
  if (maxLen < 0) maxLen = 0;
  if (maxLen > SEGLEN) maxLen = SEGLEN;

  for (unsigned i=0; i<maxLen; i++) {                                    // The louder the sound, the wider the soundbar. By Andrew Tuline.
    uint8_t index = perlin8(i*volumeSmth+SEGENV.aux0, SEGENV.aux1+i*volumeSmth);  // Get a value from the noise function. I'm using both x and y axis.
    SEGMENT.setPixelColor(i, SEGMENT.color_from_palette(index, false, PALETTE_SOLID_WRAP, 0));
  }

  SEGENV.aux0+=beatsin8_t(5,0,10);
  SEGENV.aux1+=beatsin8_t(4,0,10);
} // mode_noisemeter()
static const char _data_FX_MODE_NOISEMETER[] PROGMEM = "Noisemeter@Fade rate,Width;!,!;!;1v;ix=128,m12=2,si=0"; // Circle, Beatsin


//////////////////////
//   * PIXELWAVE    //
//////////////////////
void mode_pixelwave(void) {                 // Pixelwave. By Andrew Tuline.
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;
  // even with 1D effect we have to take logic for 2D segments for allocation as fill_solid() fills whole segment

  if (SEGENV.call == 0) {
    SEGMENT.fill(BLACK);
  }

  um_data_t *um_data = getAudioData();
  int volumeRaw    = *(int16_t*)um_data->u_data[1];

  uint8_t secondHand = micros()/(256-SEGMENT.speed)/500+1 % 16;
  if (SEGENV.aux0 != secondHand) {
    SEGENV.aux0 = secondHand;

    uint8_t pixBri = volumeRaw * SEGMENT.intensity / 64;

    SEGMENT.setPixelColor(SEGLEN/2, color_blend(SEGCOLOR(1), SEGMENT.color_from_palette(strip.now, false, PALETTE_SOLID_WRAP, 0), pixBri));
    for (unsigned i = SEGLEN - 1; i > SEGLEN/2; i--) SEGMENT.setPixelColor(i, SEGMENT.getPixelColor(i-1)); //move to the left
    for (unsigned i = 0; i < SEGLEN/2; i++)          SEGMENT.setPixelColor(i, SEGMENT.getPixelColor(i+1)); // move to the right
  }
} // mode_pixelwave()
static const char _data_FX_MODE_PIXELWAVE[] PROGMEM = "Pixelwave@!,Sensitivity;!,!;!;1v;ix=64,m12=2,si=0"; // Circle, Beatsin


//////////////////////
//   * PLASMOID     //
//////////////////////
typedef struct Plasphase {
  int16_t    thisphase;
  int16_t    thatphase;
} plasphase;

void mode_plasmoid(void) {                  // Plasmoid. By Andrew Tuline.
  // even with 1D effect we have to take logic for 2D segments for allocation as fill_solid() fills whole segment
  if (!SEGENV.allocateData(sizeof(plasphase))) FX_FALLBACK_STATIC; //allocation failed
  Plasphase* plasmoip = reinterpret_cast<Plasphase*>(SEGENV.data);

  um_data_t *um_data = getAudioData();
  float   volumeSmth   = *(float*)  um_data->u_data[0];

  SEGMENT.fadeToBlackBy(32);

  plasmoip->thisphase += beatsin8_t(6,-4,4);                          // You can change direction and speed individually.
  plasmoip->thatphase += beatsin8_t(7,-4,4);                          // Two phase values to make a complex pattern. By Andrew Tuline.

  for (unsigned i = 0; i < SEGLEN; i++) {                          // For each of the LED's in the strand, set a brightness based on a wave as follows.
    // updated, similar to "plasma" effect - softhack007
    uint8_t thisbright = cubicwave8(((i*(1 + (3*SEGMENT.speed/32)))+plasmoip->thisphase) & 0xFF)/2;
    thisbright += cos8_t(((i*(97 +(5*SEGMENT.speed/32)))+plasmoip->thatphase) & 0xFF)/2; // Let's munge the brightness a bit and animate it all with the phases.

    uint8_t colorIndex=thisbright;
    if (volumeSmth * SEGMENT.intensity / 64 < thisbright) {thisbright = 0;}

    SEGMENT.addPixelColor(i, color_blend(SEGCOLOR(1), SEGMENT.color_from_palette(colorIndex, false, PALETTE_SOLID_WRAP, 0), thisbright));
  }
} // mode_plasmoid()
static const char _data_FX_MODE_PLASMOID[] PROGMEM = "Plasmoid@Phase,# of pixels;!,!;!;01v;sx=128,ix=128,m12=0,si=0"; // Pixels, Beatsin


//////////////////////
//   * PUDDLES      //
//////////////////////
// Puddles/Puddlepeak By Andrew Tuline. Merged by @dedehai
void mode_puddles_base(bool peakdetect) {
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;
  unsigned size = 0;
  uint8_t fadeVal = map(SEGMENT.speed, 0, 255, 224, 254);
  unsigned pos = hw_random16(SEGLEN);                          // Set a random starting position.
  SEGMENT.fade_out(fadeVal);

  um_data_t *um_data = getAudioData();
  int volumeRaw    = *(int16_t*)um_data->u_data[1];
  uint8_t samplePeak = *(uint8_t*)um_data->u_data[3];
  uint8_t *maxVol    =  (uint8_t*)um_data->u_data[6];
  uint8_t *binNum    =  (uint8_t*)um_data->u_data[7];
  float   volumeSmth   = *(float*)  um_data->u_data[0];

  if(peakdetect) {                                          // puddles peak
    *binNum = SEGMENT.custom1;                              // Select a bin.
    *maxVol = SEGMENT.custom2 / 2;                          // Our volume comparator.
    if (samplePeak == 1) {
      size = volumeSmth * SEGMENT.intensity /256 /4 + 1;    // Determine size of the flash based on the volume.
      if (pos+size>= SEGLEN) size = SEGLEN - pos;
    }
  }
  else {                                                    // puddles  
    if (volumeRaw > 1) {
      size = volumeRaw * SEGMENT.intensity /256 /8 + 1;     // Determine size of the flash based on the volume.
      if (pos+size >= SEGLEN) size = SEGLEN - pos;
    } 
  }
  
  for (unsigned i=0; i<size; i++) {                          // Flash the LED's.
    SEGMENT.setPixelColor(pos+i, SEGMENT.color_from_palette(strip.now, false, PALETTE_SOLID_WRAP, 0));
  }
}

void mode_puddlepeak(void) {                // Puddlepeak. By Andrew Tuline.
  mode_puddles_base(true);
} 
static const char _data_FX_MODE_PUDDLEPEAK[] PROGMEM = "Puddlepeak@Fade rate,Puddle size,Select bin,Volume (min);!,!;!;1v;c2=0,m12=0,si=0"; // Pixels, Beatsin

void mode_puddles(void) {                   // Puddles. By Andrew Tuline.
  mode_puddles_base(false);
} 
static const char _data_FX_MODE_PUDDLES[] PROGMEM = "Puddles@Fade rate,Puddle size;!,!;!;1v;m12=0,si=0"; // Pixels, Beatsin


//////////////////////
//     * PIXELS     //
//////////////////////
void mode_pixels(void) {                    // Pixels. By Andrew Tuline.
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;

  if (!SEGENV.allocateData(32*sizeof(uint8_t))) FX_FALLBACK_STATIC; //allocation failed
  uint8_t *myVals = reinterpret_cast<uint8_t*>(SEGENV.data); // Used to store a pile of samples because WLED frame rate and WLED sample rate are not synchronized. Frame rate is too low.

  um_data_t *um_data;
  if (!UsermodManager::getUMData(&um_data, USERMOD_ID_AUDIOREACTIVE)) {
    um_data = simulateSound(SEGMENT.soundSim);
  }
  float   volumeSmth   = *(float*)  um_data->u_data[0];

  myVals[strip.now%32] = volumeSmth;    // filling values semi randomly

  SEGMENT.fade_out(64+(SEGMENT.speed>>1));

  for (int i=0; i <SEGMENT.intensity/8; i++) {
    unsigned segLoc = hw_random16(SEGLEN);                    // 16 bit for larger strands of LED's.
    SEGMENT.setPixelColor(segLoc, color_blend(SEGCOLOR(1), SEGMENT.color_from_palette(myVals[i%32]+i*4, false, PALETTE_SOLID_WRAP, 0), uint8_t(volumeSmth)));
  }
} // mode_pixels()
static const char _data_FX_MODE_PIXELS[] PROGMEM = "Pixels@Fade rate,# of pixels;!,!;!;1v;m12=0,si=0"; // Pixels, Beatsin

//////////////////////
//    ** Blurz      //
//////////////////////
void mode_blurz(void) {                    // Blurz. By Andrew Tuline.
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;
  // even with 1D effect we have to take logic for 2D segments for allocation as fill_solid() fills whole segment

  um_data_t *um_data = getAudioData();
  uint8_t *fftResult = (uint8_t*)um_data->u_data[2];

  if (SEGENV.call == 0) {
    SEGMENT.fill(BLACK);
    SEGENV.aux0 = 0;
  }

  int fadeoutDelay = (256 - SEGMENT.speed) / 32;
  if ((fadeoutDelay <= 1 ) || ((SEGENV.call % fadeoutDelay) == 0)) SEGMENT.fade_out(SEGMENT.speed);

  SEGENV.step += FRAMETIME;
  if (SEGENV.step > SPEED_FORMULA_L) {
    unsigned segLoc = hw_random16(SEGLEN);
    SEGMENT.setPixelColor(segLoc, color_blend(SEGCOLOR(1), SEGMENT.color_from_palette(2*fftResult[SEGENV.aux0%16]*240/max(1, (int)SEGLEN-1), false, PALETTE_SOLID_WRAP, 0), uint8_t(2*fftResult[SEGENV.aux0%16])));
    ++(SEGENV.aux0) %= 16; // make sure it doesn't cross 16

    SEGENV.step = 1;
    SEGMENT.blur(SEGMENT.intensity); // note: blur > 210 results in a alternating pattern, this could be fixed by mapping but some may like it (very old bug)
  }
} // mode_blurz()
static const char _data_FX_MODE_BLURZ[] PROGMEM = "Blurz@Fade rate,Blur;!,Color mix;!;1f;m12=0,si=0"; // Pixels, Beatsin


/////////////////////////
//   ** DJLight        //
/////////////////////////
void mode_DJLight(void) {                   // Written by ??? Adapted by Will Tatam.
  // No need to prevent from executing on single led strips, only mid will be set (mid = 0)
  const int mid = SEGLEN / 2;

  um_data_t *um_data = getAudioData();
  uint8_t *fftResult = (uint8_t*)um_data->u_data[2];

  if (SEGENV.call == 0) {
    SEGMENT.fill(BLACK);
  }

  uint8_t secondHand = micros()/(256-SEGMENT.speed)/500+1 % 64;
  if (SEGENV.aux0 != secondHand) {                        // Triggered millis timing.
    SEGENV.aux0 = secondHand;

    CRGB color = CRGB(gamma8inv(fftResult[15]/2), gamma8inv(fftResult[5]/2), gamma8inv(fftResult[0]/2)); // apply gamma inversion to restor pre 16.0 looks
    SEGMENT.setPixelColor(mid, color.fadeToBlackBy(map(fftResult[4], 0, 255, 255, 4)));     // TODO - Update

    // if SEGLEN equals 1 these loops won't execute
    for (int i = SEGLEN - 1; i > mid; i--)   SEGMENT.setPixelColor(i, SEGMENT.getPixelColor(i-1)); // move to the left
    for (int i = 0; i < mid; i++)            SEGMENT.setPixelColor(i, SEGMENT.getPixelColor(i+1)); // move to the right
  }
} // mode_DJLight()
static const char _data_FX_MODE_DJLIGHT[] PROGMEM = "DJ Light@Speed;;;01f;m12=2,si=0"; // Circle, Beatsin


////////////////////
//   ** Freqmap   //
////////////////////
void mode_freqmap(void) {                   // Map FFT_MajorPeak to SEGLEN. Would be better if a higher framerate.
  if (SEGLEN <= 1) FX_FALLBACK_STATIC;
  // Start frequency = 60 Hz and log10(60) = 1.78
  // End frequency = MAX_FREQUENCY in Hz and lo10(MAX_FREQUENCY) = MAX_FREQ_LOG10

  um_data_t *um_data = getAudioData();
  float FFT_MajorPeak = *(float*)um_data->u_data[4];
  float my_magnitude  = *(float*)um_data->u_data[5] / 4.0f;
  if (FFT_MajorPeak < 1) FFT_MajorPeak = 1;                                         // log10(0) is "forbidden" (throws exception)

  if (SEGENV.call == 0) SEGMENT.fill(BLACK);
  int fadeoutDelay = (256 - SEGMENT.speed) / 32;
  if ((fadeoutDelay <= 1 ) || ((SEGENV.call % fadeoutDelay) == 0)) SEGMENT.fade_out(SEGMENT.speed);

  int locn = (log10f((float)FFT_MajorPeak) - 1.78f) * (float)SEGLEN/(MAX_FREQ_LOG10 - 1.78f);  // log10 frequency range is from 1.78 to 3.71. Let's scale to SEGLEN.
  if (locn < 1) locn = 0; // avoid underflow

  if (locn >= (int)SEGLEN) locn = SEGLEN-1;
  unsigned pixCol = (log10f(FFT_MajorPeak) - 1.78f) * 255.0f/(MAX_FREQ_LOG10 - 1.78f);   // Scale log10 of frequency values to the 255 colour index.
  if (FFT_MajorPeak < 61.0f) pixCol = 0;                                                 // handle underflow

  uint8_t bright = (uint8_t)my_magnitude;

  SEGMENT.setPixelColor(locn, color_blend(SEGCOLOR(1), SEGMENT.color_from_palette(SEGMENT.intensity+pixCol, false, PALETTE_SOLID_WRAP, 0), bright));
} // mode_freqmap()
static const char _data_FX_MODE_FREQMAP[] PROGMEM = "Freqmap@Fade rate,Starting color;!,!;!;1f;m12=0,si=0"; // Pixels, Beatsin


///////////////////////
//   ** Freqmatrix   //
///////////////////////
void mode_freqmatrix(void) {                // Freqmatrix. By Andreas Pleschung.
  // No need to prevent from executing on single led strips, we simply change pixel 0 each time and avoid the shift
  um_data_t *um_data = getAudioData();
  float FFT_MajorPeak = *(float*)um_data->u_data[4];
  float volumeSmth    = *(float*)um_data->u_data[0];

  if (SEGENV.call == 0) {
    SEGMENT.fill(BLACK);
  }

  uint8_t secondHand = micros()/(256-SEGMENT.speed)/500 % 16;
  if(SEGENV.aux0 != secondHand) {
    SEGENV.aux0 = secondHand;

    uint8_t sensitivity = map(SEGMENT.custom3, 0, 31, 1, 10); // reduced resolution slider
    int pixVal = (volumeSmth * SEGMENT.intensity * sensitivity) / 256.0f;
    if (pixVal > 255) pixVal = 255;

    float intensity = map(pixVal, 0, 255, 0, 100) / 100.0f;  // make a brightness from the last avg

    CRGB color = CRGB::Black;

    if (FFT_MajorPeak > MAX_FREQUENCY) FFT_MajorPeak = 1;
    // MajorPeak holds the freq. value which is most abundant in the last sample.
    // With our sampling rate of 10240Hz we have a usable freq range from roughly 80Hz to 10240/2 Hz
    // we will treat everything with less than 65Hz as 0

    if (FFT_MajorPeak < 80) {
      color = CRGB::Black;
    } else {
      int upperLimit = 80 + 42 * SEGMENT.custom2;
      int lowerLimit = 80 + 3 * SEGMENT.custom1;
      uint8_t i =  lowerLimit!=upperLimit ? map(FFT_MajorPeak, lowerLimit, upperLimit, 0, 255) : FFT_MajorPeak;  // may under/overflow - so we enforce uint8_t
      unsigned b = 255 * intensity;
      if (b > 255) b = 255;
      color = CHSV(i, 240, gamma8inv(b)); // use gamma inversion on brightness to restore pre 16.0 looks
    }

    // shift the pixels one pixel up
    SEGMENT.setPixelColor(0, color);
    // if SEGLEN equals 1 this loop won't execute
    for (int i = SEGLEN - 1; i > 0; i--) SEGMENT.setPixelColor(i, SEGMENT.getPixelColor(i-1)); //move to the left
  }
} // mode_freqmatrix()
static const char _data_FX_MODE_FREQMATRIX[] PROGMEM = "Freqmatrix@Speed,Sound effect,Low bin,High bin,Sensitivity;;;01f;m12=3,si=0"; // Corner, Beatsin


//////////////////////
//   ** Freqpixels  //
//////////////////////
// Start frequency = 60 Hz and log10(60) = 1.78
// End frequency = 5120 Hz and lo10(5120) = 3.71
//  SEGMENT.speed select faderate
//  SEGMENT.intensity select colour index
void mode_freqpixels(void) {                // Freqpixel. By Andrew Tuline.
  um_data_t *um_data = getAudioData();
  float FFT_MajorPeak = *(float*)um_data->u_data[4];
  float my_magnitude  = *(float*)um_data->u_data[5] / 16.0f;
  if (FFT_MajorPeak < 1) FFT_MajorPeak = 1.0f; // log10(0) is "forbidden" (throws exception)

  // this code translates to speed * (2 - speed/255) which is a) speed*2 or b) speed (when speed is 255)
  // and since fade_out() can only take 0-255 it will behave incorrectly when speed > 127
  //uint16_t fadeRate = 2*SEGMENT.speed - SEGMENT.speed*SEGMENT.speed/255;    // Get to 255 as quick as you can.
  unsigned fadeRate = SEGMENT.speed*SEGMENT.speed; // Get to 255 as quick as you can.
  fadeRate = map(fadeRate, 0, 65535, 1, 255);

  int fadeoutDelay = (256 - SEGMENT.speed) / 64;
  if ((fadeoutDelay <= 1 ) || ((SEGENV.call % fadeoutDelay) == 0)) SEGMENT.fade_out(fadeRate);

  uint8_t pixCol = (log10f(FFT_MajorPeak) - 1.78f) * 255.0f/(MAX_FREQ_LOG10 - 1.78f);  // Scale log10 of frequency values to the 255 colour index.
  if (FFT_MajorPeak < 61.0f) pixCol = 0;                                               // handle underflow
  for (int i=0; i < SEGMENT.intensity/32+1; i++) {
    unsigned locn = hw_random16(0,SEGLEN);
    SEGMENT.setPixelColor(locn, color_blend(SEGCOLOR(1), SEGMENT.color_from_palette(SEGMENT.intensity+pixCol, false, PALETTE_SOLID_WRAP, 0), (uint8_t)my_magnitude));
  }
} // mode_freqpixels()
static const char _data_FX_MODE_FREQPIXELS[] PROGMEM = "Freqpixels@Fade rate,Starting color and # of pixels;!,!,;!;1f;m12=0,si=0"; // Pixels, Beatsin


//////////////////////
//   ** Freqwave    //
//////////////////////
// Assign a color to the central (starting pixels) based on the predominant frequencies and the volume. The color is being determined by mapping the MajorPeak from the FFT
// and then mapping this to the HSV color circle. Currently we are sampling at 10240 Hz, so the highest frequency we can look at is 5120Hz.
//
// SEGMENT.custom1: the lower cut off point for the FFT. (many, most time the lowest values have very little information since they are FFT conversion artifacts. Suggested value is close to but above 0
// SEGMENT.custom2: The high cut off point. This depends on your sound profile. Most music looks good when this slider is between 50% and 100%.
// SEGMENT.custom3: "preamp" for the audio signal for audio10.
//
// I suggest that for this effect you turn the brightness to 95%-100% but again it depends on your soundprofile you find yourself in.
// Instead of using colorpalettes, This effect works on the HSV color circle with red being the lowest frequency
//
// As a compromise between speed and accuracy we are currently sampling with 10240Hz, from which we can then determine with a 512bin FFT our max frequency is 5120Hz.
// Depending on the music stream you have you might find it useful to change the frequency mapping.
void mode_freqwave(void) {                  // Freqwave. By Andreas Pleschung.
  // As before, this effect can also work on single pixels, we just lose the shifting effect
  um_data_t *um_data = getAudioData();
  float FFT_MajorPeak = *(float*)um_data->u_data[4];
  float volumeSmth    = *(float*)um_data->u_data[0];

  if (SEGENV.call == 0) {
    SEGMENT.fill(BLACK);
  }

  uint8_t secondHand = micros()/(256-SEGMENT.speed)/500 % 16;
  if(SEGENV.aux0 != secondHand) {
    SEGENV.aux0 = secondHand;

    float sensitivity = mapf(SEGMENT.custom3, 1, 31, 1, 10); // reduced resolution slider
    float pixVal = min(255.0f, volumeSmth * (float)SEGMENT.intensity / 256.0f * sensitivity);
    float intensity = mapf(pixVal, 0.0f, 255.0f, 0.0f, 100.0f) / 100.0f;  // make a brightness from the last avg

    CRGB color = 0;

    if (FFT_MajorPeak > MAX_FREQUENCY) FFT_MajorPeak = 1.0f;
    // MajorPeak holds the freq. value which is most abundant in the last sample.
    // With our sampling rate of 10240Hz we have a usable freq range from roughly 80Hz to 10240/2 Hz
    // we will treat everything with less than 65Hz as 0

    if (FFT_MajorPeak < 80) {
      color = CRGB::Black;
    } else {
      int upperLimit = 80 + 42 * SEGMENT.custom2;
      int lowerLimit = 80 + 3 * SEGMENT.custom1;
      uint8_t i =  lowerLimit!=upperLimit ? map(FFT_MajorPeak, lowerLimit, upperLimit, 0, 255) : FFT_MajorPeak; // may under/overflow - so we enforce uint8_t
      unsigned b = min(255.0f, 255.0f * intensity);
      color = CHSV(i, 240, gamma8inv(b)); // use gamma inversion on brightness to restore pre 16.0 looks
    }

    SEGMENT.setPixelColor(SEGLEN/2, color);

    // shift the pixels one pixel outwards
    // if SEGLEN equals 1 these loops won't execute
    for (unsigned i = SEGLEN - 1; i > SEGLEN/2; i--) SEGMENT.setPixelColor(i, SEGMENT.getPixelColor(i-1)); //move to the left
    for (unsigned i = 0; i < SEGLEN/2; i++)          SEGMENT.setPixelColor(i, SEGMENT.getPixelColor(i+1)); // move to the right
  }
} // mode_freqwave()
static const char _data_FX_MODE_FREQWAVE[] PROGMEM = "Freqwave@Speed,Sound effect,Low bin,High bin,Pre-amp;;;01f;m12=2,si=0"; // Circle, Beatsin


//////////////////////
//   ** Noisemove   //
//////////////////////
void mode_noisemove(void) {                 // Noisemove.    By: Andrew Tuline
  um_data_t *um_data = getAudioData();
  uint8_t *fftResult = (uint8_t*)um_data->u_data[2];

  int fadeoutDelay = (256 - SEGMENT.speed) / 96;
  if ((fadeoutDelay <= 1 ) || ((SEGENV.call % fadeoutDelay) == 0)) SEGMENT.fadeToBlackBy(4+ SEGMENT.speed/4);

  uint8_t numBins = map(SEGMENT.intensity,0,255,0,16);    // Map slider to fftResult bins.
  for (int i=0; i<numBins; i++) {                         // How many active bins are we using.
    unsigned locn = perlin16(strip.now*SEGMENT.speed+i*50000, strip.now*SEGMENT.speed);   // Get a new pixel location from moving noise.
    // if SEGLEN equals 1 locn will be always 0, hence we set the first pixel only
    locn = map(locn, 7500, 58000, 0, SEGLEN-1);           // Map that to the length of the strand, and ensure we don't go over.
    SEGMENT.setPixelColor(locn, color_blend(SEGCOLOR(1), SEGMENT.color_from_palette(i*64, false, PALETTE_SOLID_WRAP, 0), uint8_t(fftResult[i % 16]*4)));
  }
} // mode_noisemove()
static const char _data_FX_MODE_NOISEMOVE[] PROGMEM = "Noisemove@Move speed,Fade rate;!,!;!;01f;m12=0,si=0"; // Pixels, Beatsin


//////////////////////
//   ** Rocktaves   //
//////////////////////
void mode_rocktaves(void) {                 // Rocktaves. Same note from each octave is same colour.    By: Andrew Tuline
  um_data_t *um_data = getAudioData();
  float   FFT_MajorPeak = *(float*)  um_data->u_data[4];
  float   my_magnitude  = *(float*)   um_data->u_data[5] / 16.0f;

  SEGMENT.fadeToBlackBy(16);                              // Just in case something doesn't get faded.

  float frTemp = FFT_MajorPeak;
  uint8_t octCount = 0;                                   // Octave counter.
  uint8_t volTemp = 0;

  volTemp = 32.0f + my_magnitude * 1.5f;                  // brightness = volume (overflows are handled in next lines)
  if (my_magnitude < 48) volTemp = 0;                     // We need to squelch out the background noise.
  if (my_magnitude > 144) volTemp = 255;                  // everything above this is full brightness

  while ( frTemp > 249 ) {
    octCount++;                                           // This should go up to 5.
    frTemp = frTemp/2;
  }

  frTemp -= 132.0f;                                       // This should give us a base musical note of C3
  frTemp  = fabsf(frTemp * 2.1f);                         // Fudge factors to compress octave range starting at 0 and going to 255;

  unsigned i = map(beatsin8_t(8+octCount*4, 0, 255, 0, octCount*8), 0, 255, 0, SEGLEN-1);
  i = constrain(i, 0U, SEGLEN-1U);
  SEGMENT.addPixelColor(i, color_blend(SEGCOLOR(1), SEGMENT.color_from_palette((uint8_t)frTemp, false, PALETTE_SOLID_WRAP, 0), volTemp));
} // mode_rocktaves()
static const char _data_FX_MODE_ROCKTAVES[] PROGMEM = "Rocktaves@;!,!;!;01f;m12=1,si=0"; // Bar, Beatsin


///////////////////////
//   ** Waterfall    //
///////////////////////
// Combines peak detection with FFT_MajorPeak and FFT_Magnitude.
void mode_waterfall(void) {                   // Waterfall. By: Andrew Tuline
  // effect can work on single pixels, we just lose the shifting effect
  unsigned dataSize = sizeof(uint32_t) * SEGLEN;
  if (!SEGENV.allocateData(dataSize)) FX_FALLBACK_STATIC; //allocation failed
  uint32_t* pixels = reinterpret_cast<uint32_t*>(SEGENV.data);

  um_data_t *um_data    = getAudioData();
  uint8_t samplePeak    = *(uint8_t*)um_data->u_data[3];
  float   FFT_MajorPeak = *(float*)  um_data->u_data[4];
  uint8_t *maxVol       =  (uint8_t*)um_data->u_data[6];
  uint8_t *binNum       =  (uint8_t*)um_data->u_data[7];
  float   my_magnitude  = *(float*)   um_data->u_data[5] / 8.0f;

  if (FFT_MajorPeak < 1) FFT_MajorPeak = 1;                                         // log10(0) is "forbidden" (throws exception)

  if (SEGENV.call == 0) {
    for (unsigned i = 0; i < SEGLEN; i++) pixels[i] = BLACK;   // may not be needed as resetIfRequired() clears buffer
    SEGENV.aux0 = 255;
    SEGMENT.custom1 = *binNum;
    SEGMENT.custom2 = *maxVol * 2;
  }

  *binNum = SEGMENT.custom1;                              // Select a bin.
  *maxVol = SEGMENT.custom2 / 2;                          // Our volume comparator.

  uint8_t secondHand = micros() / (256-SEGMENT.speed)/500 + 1 % 16;
  if (SEGENV.aux0 != secondHand) {                        // Triggered millis timing.
    SEGENV.aux0 = secondHand;

    //uint8_t pixCol = (log10f((float)FFT_MajorPeak) - 2.26f) * 177;  // 10Khz sampling - log10 frequency range is from 2.26 (182hz) to 3.7 (5012hz). Let's scale accordingly.
    uint8_t pixCol = (log10f(FFT_MajorPeak) - 2.26f) * 150;           // 22Khz sampling - log10 frequency range is from 2.26 (182hz) to 3.967 (9260hz). Let's scale accordingly.
    if (FFT_MajorPeak < 182.0f) pixCol = 0;                           // handle underflow

    unsigned k = SEGLEN-1;
    if (samplePeak) {
      pixels[k] = (uint32_t)CRGB(CHSV(92,92,gamma8inv(92))); // use gamma inversion on brightness to restore pre 16.0 looks
    } else {
      pixels[k] = color_blend(SEGCOLOR(1), SEGMENT.color_from_palette(pixCol+SEGMENT.intensity, false, PALETTE_SOLID_WRAP, 0), (uint8_t)my_magnitude);
    }
    SEGMENT.setPixelColor(k, pixels[k]);
    // loop will not execute if SEGLEN equals 1
    for (unsigned i = 0; i < k; i++) {
      pixels[i] = pixels[i+1]; // shift left
      SEGMENT.setPixelColor(i, pixels[i]);
    }
  }
} // mode_waterfall()
static const char _data_FX_MODE_WATERFALL[] PROGMEM = "Waterfall@!,Adjust color,Select bin,Volume (min);!,!;!;01f;c2=0,m12=2,si=0"; // Circles, Beatsin


#ifndef WLED_DISABLE_2D
/////////////////////////
//     ** 2D GEQ       //
/////////////////////////
void mode_2DGEQ(void) { // By Will Tatam. Code reduction by Ewoud Wijma.
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const int NUM_BANDS = map(SEGMENT.custom1, 0, 255, 1, 16);
  const int CENTER_BIN = map(SEGMENT.custom3, 0, 31, 0, 15);
  const int cols = SEG_W;
  const int rows = SEG_H;

  if (!SEGENV.allocateData(cols*sizeof(uint16_t))) FX_FALLBACK_STATIC; //allocation failed
  uint16_t *previousBarHeight = reinterpret_cast<uint16_t*>(SEGENV.data); //array of previous bar heights per frequency band

  um_data_t *um_data = getAudioData();
  uint8_t *fftResult = (uint8_t*)um_data->u_data[2];

  if (SEGENV.call == 0) for (int i=0; i<cols; i++) previousBarHeight[i] = 0;

  bool rippleTime = false;
  if (strip.now - SEGENV.step >= (256U - SEGMENT.intensity)) {
    SEGENV.step = strip.now;
    rippleTime = true;
  }

  int fadeoutDelay = (256 - SEGMENT.speed) / 64;
  if ((fadeoutDelay <= 1 ) || ((SEGENV.call % fadeoutDelay) == 0)) SEGMENT.fadeToBlackBy(SEGMENT.speed);

  for (int x=0; x < cols; x++) {
    int band = map(x, 0, cols, 0, NUM_BANDS);
    if (NUM_BANDS < 16) {
        int startBin = constrain(CENTER_BIN - NUM_BANDS/2, 0, 15 - NUM_BANDS + 1);
        if(NUM_BANDS <= 1)
          band = CENTER_BIN; // map() does not work for single band
        else
          band = map(band, 0, NUM_BANDS - 1, startBin, startBin + NUM_BANDS - 1);
    }
    band = constrain(band, 0, 15);
    unsigned colorIndex = band * 17;
    int barHeight  = map(fftResult[band], 0, 255, 0, rows); // do not subtract -1 from rows here
    if (barHeight > previousBarHeight[x]) previousBarHeight[x] = barHeight; //drive the peak up

    uint32_t ledColor = BLACK;
    for (int y=0; y < barHeight; y++) {
      if (SEGMENT.check1) //color_vertical / color bars toggle
        colorIndex = map(y, 0, rows-1, 0, 255);

      ledColor = SEGMENT.color_from_palette(colorIndex, false, PALETTE_SOLID_WRAP, 0);
      SEGMENT.setPixelColorXY(x, rows-1 - y, ledColor);
    }
    if (previousBarHeight[x] > 0)
      SEGMENT.setPixelColorXY(x, rows - previousBarHeight[x], (SEGCOLOR(2) != BLACK) ? SEGCOLOR(2) : ledColor);

    if (rippleTime && previousBarHeight[x]>0) previousBarHeight[x]--;    //delay/ripple effect
  }
} // mode_2DGEQ()
static const char _data_FX_MODE_2DGEQ[] PROGMEM = "GEQ@Fade speed,Ripple decay,# of bands,,Bin,Color bars;!,,Peaks;!;2f;c1=255,c2=64,pal=11,si=0,c3=0";


/////////////////////////
//  ** 2D Funky plank  //
/////////////////////////
void mode_2DFunkyPlank(void) {              // Written by ??? Adapted by Will Tatam.
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;

  int NUMB_BANDS = map(SEGMENT.custom1, 0, 255, 1, 16);
  int barWidth = (cols / NUMB_BANDS);
  int bandInc = 1;
  if (barWidth == 0) {
    // Matrix narrower than fft bands
    barWidth = 1;
    bandInc = (NUMB_BANDS / cols);
  }

  um_data_t *um_data = getAudioData();
  uint8_t *fftResult = (uint8_t*)um_data->u_data[2];

  if (SEGENV.call == 0) {
    SEGMENT.fill(BLACK);
  }

  uint8_t secondHand = micros()/(256-SEGMENT.speed)/500+1 % 64;
  if (SEGENV.aux0 != secondHand) {                        // Triggered millis timing.
    SEGENV.aux0 = secondHand;

    // display values of
    int b = 0;
    for (int band = 0; band < NUMB_BANDS; band += bandInc, b++) {
      int hue = fftResult[band % 16];
      int v = map(fftResult[band % 16], 0, 255, 10, 255);
      for (int w = 0; w < barWidth; w++) {
         int xpos = (barWidth * b) + w;
         SEGMENT.setPixelColorXY(xpos, 0, CHSV(hue, 255, gamma8inv(v))); // use gamma inversion on brightness to restore original pre 16.0 looks
      }
    }

    // Update the display:
    for (int i = (rows - 1); i > 0; i--) {
      for (int j = (cols - 1); j >= 0; j--) {
        SEGMENT.setPixelColorXY(j, i, SEGMENT.getPixelColorXY(j, i-1));
      }
    }
  }
} // mode_2DFunkyPlank
static const char _data_FX_MODE_2DFUNKYPLANK[] PROGMEM = "Funky Plank@Scroll speed,,# of bands;;;2f;si=0"; // Beatsin


/////////////////////////
//     2D Akemi        //
/////////////////////////
static uint8_t akemi[] PROGMEM = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,2,2,2,2,2,2,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,2,2,3,3,3,3,3,3,2,2,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,2,3,3,0,0,0,0,0,0,3,3,2,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,2,3,0,0,0,6,5,5,4,0,0,0,3,2,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,2,3,0,0,6,6,5,5,5,5,4,4,0,0,3,2,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,2,3,0,6,5,5,5,5,5,5,5,5,4,0,3,2,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,2,3,0,6,5,5,5,5,5,5,5,5,5,5,4,0,3,2,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,3,2,0,6,5,5,5,5,5,5,5,5,5,5,4,0,2,3,0,0,0,0,0,0,0,
  0,0,0,0,0,0,3,2,3,6,5,5,7,7,5,5,5,5,7,7,5,5,4,3,2,3,0,0,0,0,0,0,
  0,0,0,0,0,2,3,1,3,6,5,1,7,7,7,5,5,1,7,7,7,5,4,3,1,3,2,0,0,0,0,0,
  0,0,0,0,0,8,3,1,3,6,5,1,7,7,7,5,5,1,7,7,7,5,4,3,1,3,8,0,0,0,0,0,
  0,0,0,0,0,8,3,1,3,6,5,5,1,1,5,5,5,5,1,1,5,5,4,3,1,3,8,0,0,0,0,0,
  0,0,0,0,0,2,3,1,3,6,5,5,5,5,5,5,5,5,5,5,5,5,4,3,1,3,2,0,0,0,0,0,
  0,0,0,0,0,0,3,2,3,6,5,5,5,5,5,5,5,5,5,5,5,5,4,3,2,3,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,6,5,5,5,5,5,7,7,5,5,5,5,5,4,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,6,5,5,5,5,5,5,5,5,5,5,5,5,4,0,0,0,0,0,0,0,0,0,
  1,0,0,0,0,0,0,0,0,6,5,5,5,5,5,5,5,5,5,5,5,5,4,0,0,0,0,0,0,0,0,2,
  0,2,2,2,0,0,0,0,0,6,5,5,5,5,5,5,5,5,5,5,5,5,4,0,0,0,0,0,2,2,2,0,
  0,0,0,3,2,0,0,0,6,5,4,4,4,4,4,4,4,4,4,4,4,4,4,4,0,0,0,2,2,0,0,0,
  0,0,0,3,2,0,0,0,6,5,5,5,5,5,5,5,5,5,5,5,5,5,5,4,0,0,0,2,3,0,0,0,
  0,0,0,0,3,2,0,0,0,0,3,3,0,3,3,0,0,3,3,0,3,3,0,0,0,0,2,2,0,0,0,0,
  0,0,0,0,3,2,0,0,0,0,3,2,0,3,2,0,0,3,2,0,3,2,0,0,0,0,2,3,0,0,0,0,
  0,0,0,0,0,3,2,0,0,3,2,0,0,3,2,0,0,3,2,0,0,3,2,0,0,2,3,0,0,0,0,0,
  0,0,0,0,0,3,2,2,2,2,0,0,0,3,2,0,0,3,2,0,0,0,3,2,2,2,3,0,0,0,0,0,
  0,0,0,0,0,0,3,3,3,0,0,0,0,3,2,0,0,3,2,0,0,0,0,3,3,3,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,3,2,0,0,3,2,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,3,2,0,0,3,2,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,3,2,0,0,3,2,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,3,2,0,0,3,2,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,3,2,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,3,2,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0
};

void mode_2DAkemi(void) {
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;

  unsigned counter = (strip.now * ((SEGMENT.speed >> 2) +2)) & 0xFFFF;
  counter = counter >> 8;

  const float lightFactor  = 0.15f;
  const float normalFactor = 0.4f;

  um_data_t *um_data;
  if (!UsermodManager::getUMData(&um_data, USERMOD_ID_AUDIOREACTIVE)) {
    um_data = simulateSound(SEGMENT.soundSim);
  }
  uint8_t *fftResult = (uint8_t*)um_data->u_data[2];
  float base = fftResult[0]/255.0f;

  //draw and color Akemi
  for (int y=0; y < rows; y++) for (int x=0; x < cols; x++) {
    CRGB color;
    CRGB soundColor = CRGB::Orange;
    CRGB faceColor  = CRGB(SEGMENT.color_wheel(counter));
    CRGB armsAndLegsColor = CRGB(SEGCOLOR(1) > 0 ? SEGCOLOR(1) : 0xFFE0A0); //default warmish white 0xABA8FF; //0xFF52e5;//
    uint8_t ak = pgm_read_byte_near(akemi + ((y * 32)/rows) * 32 + (x * 32)/cols); // akemi[(y * 32)/rows][(x * 32)/cols]
    switch (ak) {
      case 3: armsAndLegsColor.r *= lightFactor;  armsAndLegsColor.g *= lightFactor;  armsAndLegsColor.b *= lightFactor;  color = armsAndLegsColor; break; //light arms and legs 0x9B9B9B
      case 2: armsAndLegsColor.r *= normalFactor; armsAndLegsColor.g *= normalFactor; armsAndLegsColor.b *= normalFactor; color = armsAndLegsColor; break; //normal arms and legs 0x888888
      case 1: color = armsAndLegsColor; break; //dark arms and legs 0x686868
      case 6: faceColor.r *= lightFactor;  faceColor.g *= lightFactor;  faceColor.b *= lightFactor;  color=faceColor; break; //light face 0x31AAFF
      case 5: faceColor.r *= normalFactor; faceColor.g *= normalFactor; faceColor.b *= normalFactor; color=faceColor; break; //normal face 0x0094FF
      case 4: color = faceColor; break; //dark face 0x007DC6
      case 7: color = SEGCOLOR(2) > 0 ? SEGCOLOR(2) : 0xFFFFFF; break; //eyes and mouth default white
      case 8: if (base > 0.4) {soundColor.r *= base; soundColor.g *= base; soundColor.b *= base; color=soundColor;} else color = armsAndLegsColor; break;
      default: color = BLACK; break;
    }

    if (SEGMENT.intensity > 128 && fftResult && fftResult[0] > 128) { //dance if base is high
      SEGMENT.setPixelColorXY(x, 0, BLACK);
      SEGMENT.setPixelColorXY(x, y+1, color);
    } else
      SEGMENT.setPixelColorXY(x, y, color);
  }

  //add geq left and right
  if (um_data && fftResult) {
    int xMax = cols/8;
    for (int x=0; x < xMax; x++) {
      unsigned band = map(x, 0, max(xMax,4), 0, 15);  // map 0..cols/8 to 16 GEQ bands
      band = constrain(band, 0, 15);
      int barHeight = map(fftResult[band], 0, 255, 0, 17*rows/32);
      uint32_t color = SEGMENT.color_from_palette((band * 35), false, PALETTE_SOLID_WRAP, 0);

      for (int y=0; y < barHeight; y++) {
        SEGMENT.setPixelColorXY(x, rows/2-y, color);
        SEGMENT.setPixelColorXY(cols-1-x, rows/2-y, color);
      }
    }
  }
} // mode_2DAkemi
static const char _data_FX_MODE_2DAKEMI[] PROGMEM = "Akemi@Color speed,Dance;Head palette,Arms & Legs,Eyes & Mouth;Face palette;2f;si=0"; //beatsin


// Distortion waves - ldirko
// https://editor.soulmatelights.com/gallery/1089-distorsion-waves
// adapted for WLED by @blazoncek, improvements by @dedehai
void mode_2Ddistortionwaves() {
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;

  uint8_t speed = SEGMENT.speed/32;
  uint8_t scale = SEGMENT.intensity/32;
  if(SEGMENT.check2) scale += 192 / (cols+rows); // zoom out some more. note: not changing scale slider for backwards compatibility

  unsigned a  = strip.now/32;
  unsigned a2 = a/2;
  unsigned a3 = a/3;
  unsigned colsScaled = cols * scale;
  unsigned rowsScaled = rows * scale;

  unsigned cx =  beatsin16_t(10-speed,0,colsScaled);
  unsigned cy =  beatsin16_t(12-speed,0,rowsScaled);
  unsigned cx1 = beatsin16_t(13-speed,0,colsScaled);
  unsigned cy1 = beatsin16_t(15-speed,0,rowsScaled);
  unsigned cx2 = beatsin16_t(17-speed,0,colsScaled);
  unsigned cy2 = beatsin16_t(14-speed,0,rowsScaled);

  byte rdistort, gdistort, bdistort;

  unsigned xoffs = 0;
  for (int x = 0; x < cols; x++) {
    xoffs += scale;
    unsigned yoffs = 0;

    for (int y = 0; y < rows; y++) {
       yoffs += scale;

      if(SEGMENT.check3) {
        // alternate mode from original code
        rdistort = cos8_t (((x+y)*8+a2)&255)>>1;
        gdistort = cos8_t (((x+y)*8+a3+32)&255)>>1;
        bdistort = cos8_t (((x+y)*8+a+64)&255)>>1;
      } else {
        rdistort = cos8_t((cos8_t(((x<<3)+a )&255)+cos8_t(((y<<3)-a2)&255)+a3   )&255)>>1;
        gdistort = cos8_t((cos8_t(((x<<3)-a2)&255)+cos8_t(((y<<3)+a3)&255)+a+32 )&255)>>1;
        bdistort = cos8_t((cos8_t(((x<<3)+a3)&255)+cos8_t(((y<<3)-a) &255)+a2+64)&255)>>1;
      }

      byte valueR = rdistort + ((a- ( ((xoffs - cx)  * (xoffs - cx)  + (yoffs - cy)  * (yoffs - cy))>>7  ))<<1);
      byte valueG = gdistort + ((a2-( ((xoffs - cx1) * (xoffs - cx1) + (yoffs - cy1) * (yoffs - cy1))>>7 ))<<1);
      byte valueB = bdistort + ((a3-( ((xoffs - cx2) * (xoffs - cx2) + (yoffs - cy2) * (yoffs - cy2))>>7 ))<<1);

      valueR = cos8_t(valueR);
      valueG = cos8_t(valueG);
      valueB = cos8_t(valueB);

      if(SEGMENT.palette == 0) {
        // use RGB values (original color mode)
        SEGMENT.setPixelColorXY(x, y, RGBW32(valueR, valueG, valueB, 0));
      } else {
        // use palette
        uint8_t brightness = (valueR + valueG + valueB) / 3;
        if(SEGMENT.check1) { // map brightness to palette index
          SEGMENT.setPixelColorXY(x, y, ColorFromPalette(SEGPALETTE, brightness, 255, LINEARBLEND_NOWRAP));
        } else {
          // color mapping: calculate hue from pixel color, map it to palette index
          CHSV hsvclr = rgb2hsv(CRGB(valueR>>2, valueG>>2, valueB>>2)); // scale colors down to not saturate for better hue extraction
          SEGMENT.setPixelColorXY(x, y, ColorFromPalette(SEGPALETTE, hsvclr.h, brightness));
        }
      }
    }
  }

  // palette mode and not filling: smear-blur to cover up palette wrapping artefacts
  if(!SEGMENT.check1 && SEGMENT.palette)
    SEGMENT.blur(200, true);
}
static const char _data_FX_MODE_2DDISTORTIONWAVES[] PROGMEM = "Distortion Waves@!,Scale,,,,Fill,Zoom,Alt;;!;2;pal=0";


//Soap
//@Stepko
//Idea from https://www.youtube.com/watch?v=DiHBgITrZck&ab_channel=StefanPetrick
// adapted for WLED by @blazoncek, optimization by @dedehai
static void soapPixels(bool isRow, uint8_t *noise3d, CRGB *pixels) {
  const int  cols = SEG_W;
  const int  rows = SEG_H;
  const auto XY   = [&](int x, int y) { return x + y * cols; };
  const auto abs  = [](int x) { return x<0 ? -x : x; };
  const int  tRC  = isRow ? rows : cols; // transpose if isRow
  const int  tCR  = isRow ? cols : rows; // transpose if isRow
  const int  amplitude = max(1, (tCR - 8) >> 3) * (1 + (SEGMENT.custom1 >> 5));
  const int  shift = 0; //(128 - SEGMENT.custom2)*2;

  CRGB ledsbuff[tCR];

  for (int i = 0; i < tRC; i++) {
    int amount   = ((int)noise3d[isRow ? i*cols : i] - 128) * amplitude + shift; // use first row/column: XY(0,i)/XY(i,0)
    int delta    = abs(amount) >> 8;
    int fraction = abs(amount) & 255;
    for (int j = 0; j < tCR; j++) {
      int zD, zF;
      if (amount < 0) {
        zD = j - delta;
        zF = zD - 1;
      } else {
        zD = j + delta;
        zF = zD + 1;
      }
      int yA = abs(zD)%tCR;
      int yB = abs(zF)%tCR;
      int xA = i;
      int xB = i;
      if (isRow) {
        std::swap(xA,yA);
        std::swap(xB,yB);
      }
      const int indxA = XY(xA,yA);
      const int indxB = XY(xB,yB);
      CRGB PixelA;
      CRGB PixelB;
      if ((zD >= 0) && (zD < tCR)) PixelA = pixels[indxA];
      else                         PixelA = ColorFromPalette(SEGPALETTE, ~noise3d[indxA]*3);
      if ((zF >= 0) && (zF < tCR)) PixelB = pixels[indxB];
      else                         PixelB = ColorFromPalette(SEGPALETTE, ~noise3d[indxB]*3);
      ledsbuff[j] = (PixelA.nscale8(ease8InOutCubic(255 - fraction))) + (PixelB.nscale8(ease8InOutCubic(fraction)));
    }
    for (int j = 0; j < tCR; j++) {
      CRGB c = ledsbuff[j];
      if (isRow) std::swap(j,i);
      SEGMENT.setPixelColorXY(i, j, pixels[XY(i,j)] = c);
      if (isRow) std::swap(j,i);
    }
  }
}

void mode_2Dsoap() {
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;
  const auto XY = [&](int x, int y) { return x + y * cols; };

  const size_t segSize = SEGMENT.width() * SEGMENT.height(); // prevent reallocation if mirrored or grouped
  const size_t dataSize = segSize * (sizeof(uint8_t) + sizeof(CRGB)); // pixels and noise
  if (!SEGENV.allocateData(dataSize + sizeof(uint32_t)*3)) FX_FALLBACK_STATIC; //allocation failed

  uint8_t  *noise3d    = reinterpret_cast<uint8_t*>(SEGENV.data);
  CRGB     *pixels     = reinterpret_cast<CRGB*>(SEGENV.data + segSize * sizeof(uint8_t));
  uint32_t *noisecoord = reinterpret_cast<uint32_t*>(SEGENV.data + dataSize); // x, y, z coordinates
  const uint32_t scale32_x = 160000U/cols;
  const uint32_t scale32_y = 160000U/rows;
  const uint32_t mov = MIN(cols,rows)*(SEGMENT.speed+2)/2;
  const uint8_t  smoothness = MIN(250,SEGMENT.intensity); // limit as >250 produces very little changes

  if (SEGENV.call == 0) for (int i = 0; i < 3; i++) noisecoord[i] = hw_random(); // init
  else                  for (int i = 0; i < 3; i++) noisecoord[i] += mov;

  for (int i = 0; i < cols; i++) {
    int32_t ioffset = scale32_x * (i - cols / 2);
    for (int j = 0; j < rows; j++) {
      int32_t joffset = scale32_y * (j - rows / 2);
      uint8_t data = perlin16(noisecoord[0] + ioffset, noisecoord[1] + joffset, noisecoord[2]) >> 8;
      noise3d[XY(i,j)] = scale8(noise3d[XY(i,j)], smoothness) + scale8(data, 255 - smoothness);
    }
  }
  // init also if dimensions changed
  if (SEGENV.call == 0 || SEGMENT.aux0 != cols || SEGMENT.aux1 != rows) {
    SEGMENT.aux0 = cols;
    SEGMENT.aux1 = rows;
    for (int i = 0; i < cols; i++) {
      for (int j = 0; j < rows; j++) {
        SEGMENT.setPixelColorXY(i, j, ColorFromPalette(SEGPALETTE,~noise3d[XY(i,j)]*3));
      }
    }
  }

  soapPixels(true,  noise3d, pixels); // rows
  soapPixels(false, noise3d, pixels); // cols
}
static const char _data_FX_MODE_2DSOAP[] PROGMEM = "Soap@!,Smoothness,Density;;!;2;pal=11";


//Idea from https://www.youtube.com/watch?v=HsA-6KIbgto&ab_channel=GreatScott%21
//Octopus (https://editor.soulmatelights.com/gallery/671-octopus)
//Stepko and Sutaburosu
// adapted for WLED by @blazoncek
void mode_2Doctopus() {
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;
  const auto XY = [&](int x, int y) { return (x%cols) + (y%rows) * cols; };
  const uint8_t mapp = 180 / MAX(cols,rows);

  typedef struct {
    uint8_t angle;
    uint8_t radius;
  } map_t;

  const size_t dataSize = SEGMENT.width() * SEGMENT.height() * sizeof(map_t); // prevent reallocation if mirrored or grouped
  if (!SEGENV.allocateData(dataSize + 2)) FX_FALLBACK_STATIC; //allocation failed

  map_t *rMap = reinterpret_cast<map_t*>(SEGENV.data);
  uint8_t *offsX = reinterpret_cast<uint8_t*>(SEGENV.data + dataSize);
  uint8_t *offsY = reinterpret_cast<uint8_t*>(SEGENV.data + dataSize + 1);

  // re-init if SEGMENT dimensions or offset changed
  if (SEGENV.call == 0 || SEGENV.aux0 != cols || SEGENV.aux1 != rows || SEGMENT.custom1 != *offsX || SEGMENT.custom2 != *offsY) {
    SEGENV.step = 0; // t
    SEGENV.aux0 = cols;
    SEGENV.aux1 = rows;
    *offsX = SEGMENT.custom1;
    *offsY = SEGMENT.custom2;
    const int C_X = (cols / 2) + ((SEGMENT.custom1 - 128)*cols)/255;
    const int C_Y = (rows / 2) + ((SEGMENT.custom2 - 128)*rows)/255;
    for (int x = 0; x < cols; x++) {
      for (int y = 0; y < rows; y++) {
        int dx = (x - C_X);
        int dy = (y - C_Y);
        rMap[XY(x, y)].angle  = int(40.7436f * atan2_t(dy, dx));  // avoid 128*atan2()/PI
        rMap[XY(x, y)].radius = sqrtf(dx * dx + dy * dy) * mapp; //thanks Sutaburosu
      }
    }
  }

  SEGENV.step += SEGMENT.speed / 32 + 1;  // 1-4 range
  for (int x = 0; x < cols; x++) {
    for (int y = 0; y < rows; y++) {
      byte angle = rMap[XY(x,y)].angle;
      byte radius = rMap[XY(x,y)].radius;
      //CRGB c = CHSV(SEGENV.step / 2 - radius, 255, sin8_t(sin8_t((angle * 4 - radius) / 4 + SEGENV.step) + radius - SEGENV.step * 2 + angle * (SEGMENT.custom3/3+1)));
      unsigned intensity = sin8_t(sin8_t((angle * 4 - radius) / 4 + SEGENV.step/2) + radius - SEGENV.step + angle * (SEGMENT.custom3/4+1));
      //intensity = map((intensity*intensity) & 0xFFFF, 0, 65535, 0, 255); // add a bit of non-linearity for cleaner display -> no longer needed with proper gamma correction
      SEGMENT.setPixelColorXY(x, y, ColorFromPalette(SEGPALETTE, SEGENV.step / 2 - radius, intensity));
    }
  }
}
static const char _data_FX_MODE_2DOCTOPUS[] PROGMEM = "Octopus@!,,Offset X,Offset Y,Legs,fasttan;;!;2;";


//Waving Cell
//@Stepko (https://editor.soulmatelights.com/gallery/1704-wavingcells)
// adapted for WLED by @blazoncek, improvements by @dedehai
void mode_2Dwavingcell() {
  if (!strip.isMatrix || !SEGMENT.is2D()) FX_FALLBACK_STATIC; // not a 2D set-up

  const int cols = SEG_W;
  const int rows = SEG_H;

  uint32_t t = (strip.now*(SEGMENT.speed + 1))>>3;
  uint32_t aX = SEGMENT.custom1/16 + 9;
  uint32_t aY = SEGMENT.custom2/16 + 1;
  uint32_t aZ = SEGMENT.custom3 + 1;
   for (int x = 0; x < cols; x++) {
    for (int y = 0; y < rows; y++) {
      uint32_t wave = sin8_t((x * aX) + sin8_t((((y<<8) + t) * aY)>>8)) + cos8_t(y * aZ); // bit shifts to increase temporal resolution
      uint8_t colorIndex = wave + (t>>(8-(SEGMENT.check2*3)));
      SEGMENT.setPixelColorXY(x, y, ColorFromPalette(SEGPALETTE, colorIndex));
    }
  }
  SEGMENT.blur(SEGMENT.intensity);
}
static const char _data_FX_MODE_2DWAVINGCELL[] PROGMEM = "Waving Cell@!,Blur,Amplitude 1,Amplitude 2,Amplitude 3,,Flow;;!;2;ix=0";

#ifndef WLED_DISABLE_PARTICLESYSTEM2D

/*
  Particle System Vortex
  Particles sprayed from center with a rotating spray
  Uses palette for particle color
  by DedeHai (Damian Schneider)
*/
#define NUMBEROFSOURCES 8
void mode_particlevortex(void) {
  if (SEGLEN == 1)
    FX_FALLBACK_STATIC;
  ParticleSystem2D *PartSys = nullptr;
  uint32_t i, j;

  if (SEGMENT.call == 0) { // initialization
    if (!initParticleSystem2D(PartSys, NUMBEROFSOURCES))
      FX_FALLBACK_STATIC; // allocation failed
    #ifdef ESP8266
    PartSys->setMotionBlur(180);
    #else
    PartSys->setMotionBlur(130);
    #endif
    for (i = 0; i < min(PartSys->numSources, (uint32_t)NUMBEROFSOURCES); i++) {
      PartSys->sources[i].source.x = (PartSys->maxX + 1) >> 1; // center
      PartSys->sources[i].source.y = (PartSys->maxY + 1) >> 1; // center
      PartSys->sources[i].maxLife = 900;
      PartSys->sources[i].minLife = 800;
    }
    PartSys->setKillOutOfBounds(true);
  }
  else
    PartSys = reinterpret_cast<ParticleSystem2D *>(SEGENV.data); // if not first call, just set the pointer to the PS

  if (PartSys == nullptr)
    FX_FALLBACK_STATIC; // something went wrong, no data!

  PartSys->updateSystem(); // update system properties (dimensions and data pointers)
  uint32_t spraycount = min(PartSys->numSources, (uint32_t)(1 + (SEGMENT.custom1 >> 5))); // number of sprays to display, 1-8
  #ifdef ESP8266
  for (i = 1; i < 4; i++) { // need static particles in the center to reduce blinking (would be black every other frame without this hack), just set them there fixed
    int partindex = (int)PartSys->usedParticles - (int)i;
    if (partindex >= 0) {
      PartSys->particles[partindex].x = (PartSys->maxX + 1) >> 1; // center
      PartSys->particles[partindex].y = (PartSys->maxY + 1) >> 1; // center
      PartSys->particles[partindex].sat = 230;
      PartSys->particles[partindex].ttl = 256; //keep alive
    }
  }
  #endif

  if (SEGMENT.check1)
    PartSys->setSmearBlur(90); // enable smear blur
  else
    PartSys->setSmearBlur(0); // disable smear blur

  // update colors of the sprays
  for (i = 0; i < spraycount; i++) {
      uint32_t coloroffset = 0xFF / spraycount;
      PartSys->sources[i].source.hue = coloroffset * i;
  }

  // set rotation direction and speed
  // can use direction flag to determine current direction
  bool direction = SEGMENT.check2; //no automatic direction change, set it to flag
  int32_t currentspeed = (int32_t)SEGENV.step; // make a signed integer out of step

  if (SEGMENT.custom2 > 0) { // automatic direction change enabled
    uint32_t changeinterval = 1040 - ((uint32_t)SEGMENT.custom2 << 2);
    direction = SEGENV.aux1 & 0x01; //set direction according to flag

    if (SEGMENT.check3) // random interval
      changeinterval = 20 + changeinterval + hw_random16(changeinterval);

    if (SEGMENT.call % changeinterval == 0) { //flip direction on next frame
      SEGENV.aux1 |= 0x02; // set the update flag (for random interval update)
      if (direction)
        SEGENV.aux1 &= ~0x01; // clear the direction flag
      else
        SEGENV.aux1 |= 0x01; // set the direction flag
    }
  }

  int32_t targetspeed = (direction ? 1 : -1) * (SEGMENT.speed << 3);
  int32_t speeddiff = targetspeed - currentspeed;
  int32_t speedincrement = speeddiff / 50;

  if (speedincrement == 0) { //if speeddiff is not zero, make the increment at least 1 so it reaches target speed
    if (speeddiff < 0)
      speedincrement = -1;
    else if (speeddiff > 0)
      speedincrement = 1;
  }

  currentspeed += speedincrement;
  SEGENV.aux0 += currentspeed;
  SEGENV.step = (uint32_t)currentspeed; //save it back

  uint16_t angleoffset = 0xFFFF / spraycount; // angle offset for an even distribution
  uint32_t skip = PS_P_HALFRADIUS / (SEGMENT.intensity + 1) + 1; // intensity is emit speed, emit less on low speeds
  if (SEGMENT.call % skip == 0) {
    j = hw_random16(spraycount); // start with random spray so all get a chance to emit a particle if maximum number of particles alive is reached.
    for (i = 0; i < spraycount; i++) { // emit one particle per spray (if available)
      PartSys->sources[j].var = (SEGMENT.custom3 >> 1); //update speed variation
      #ifdef ESP8266
      if (SEGMENT.call & 0x01) // every other frame, do not emit to save particles
      #endif
      PartSys->angleEmit(PartSys->sources[j], SEGENV.aux0 + angleoffset * j, (SEGMENT.intensity >> 2)+1);
      j = (j + 1) % spraycount;
    }
  }
  PartSys->update(); //update all particles and render to frame
}
#undef NUMBEROFSOURCES
static const char _data_FX_MODE_PARTICLEVORTEX[] PROGMEM = "PS Vortex@Rotation Speed,Particle Speed,Arms,Flip,Nozzle,Smear,Direction,Random Flip;;!;2;pal=27,c1=200,c2=0,c3=0";

/*
  Particle Fireworks
  Rockets shoot up and explode in a random color, sometimes in a defined pattern
  by DedeHai (Damian Schneider)
*/
#define NUMBEROFSOURCES 8

void mode_particlefireworks(void) {
  ParticleSystem2D *PartSys = nullptr;
  uint32_t numRockets;

  if (SEGMENT.call == 0) { // initialization
    if (!initParticleSystem2D(PartSys, NUMBEROFSOURCES))
      FX_FALLBACK_STATIC; // allocation failed

    PartSys->setKillOutOfBounds(true); // out of bounds particles dont return (except on top, taken care of by gravity setting)
    PartSys->setWallHardness(120); // ground bounce is fixed
    numRockets = min(PartSys->numSources, (uint32_t)NUMBEROFSOURCES);
    for (uint32_t j = 0; j < numRockets; j++) {
      PartSys->sources[j].source.ttl = 500 * j; // first rocket starts immediately, others follow soon
      PartSys->sources[j].source.vy = -1; // at negative speed, no particles are emitted and if rocket dies, it will be relaunched
    }
  }
  else
    PartSys = reinterpret_cast<ParticleSystem2D *>(SEGENV.data); // if not first call, just set the pointer to the PS

  if (PartSys == nullptr)
    FX_FALLBACK_STATIC; // something went wrong, no data!

  PartSys->updateSystem(); // update system properties (dimensions and data pointers)
  numRockets = map(SEGMENT.speed, 0 , 255, 4, min(PartSys->numSources, (uint32_t)NUMBEROFSOURCES));

  PartSys->setWrapX(SEGMENT.check1);
  PartSys->setBounceY(SEGMENT.check2);
  PartSys->setGravity(map(SEGMENT.custom3, 0, 31, SEGMENT.check2 ? 1 : 0, 10)); // if bounded, set gravity to minimum of 1 or they will bounce at top
  PartSys->setMotionBlur(map(SEGMENT.custom2, 0, 255, 0, 245)); // anable motion blur

  // update the rockets, set the speed state
  for (uint32_t j = 0; j < numRockets; j++) {
      PartSys->applyGravity(PartSys->sources[j].source);
      PartSys->particleMoveUpdate(PartSys->sources[j].source, PartSys->sources[j].sourceFlags);
      if (PartSys->sources[j].source.ttl == 0) {
        if (PartSys->sources[j].source.vy > 0) { // rocket has died and is moving up. stop it so it will explode (is handled in the code below)
          PartSys->sources[j].source.vy = 0;
        }
        else if (PartSys->sources[j].source.vy < 0) { // rocket is exploded and time is up (ttl=0 and negative speed), relaunch it
          PartSys->sources[j].source.y = PS_P_RADIUS; // start from bottom
          PartSys->sources[j].source.x = (PartSys->maxX >> 2) + hw_random(PartSys->maxX >> 1); // centered half
          PartSys->sources[j].source.vy = (SEGMENT.custom3) + hw_random16(SEGMENT.custom1 >> 3) + 5; // rocket speed TODO: need to adjust for segment height
          PartSys->sources[j].source.vx = hw_random16(7) - 3; // not perfectly straight up
          PartSys->sources[j].source.sat = 30; // low saturation -> exhaust is off-white
          PartSys->sources[j].source.ttl = hw_random16(SEGMENT.custom1) + (SEGMENT.custom1 >> 1); // set fuse time
          PartSys->sources[j].maxLife = 40; // exhaust particle life
          PartSys->sources[j].minLife = 10;
          PartSys->sources[j].vx = 0;  // emitting speed
          PartSys->sources[j].vy = -5;  // emitting speed
          PartSys->sources[j].var = 4; // speed variation around vx,vy (+/- var)
        }
     }
  }
  // check each rocket's state and emit particles according to its state: moving up = emit exhaust, at top = explode; falling down = standby time
  uint32_t emitparticles, frequency, baseangle, hueincrement; // number of particles to emit for each rocket's state
  // variables for circular explosions
  [[maybe_unused]] int32_t speed, currentspeed, speedvariation, percircle;
  int32_t counter = 0;
  [[maybe_unused]] uint16_t angle;
  [[maybe_unused]] unsigned angleincrement;
  bool circularexplosion = false;

  // emit particles for each rocket
  for (uint32_t j = 0; j < numRockets; j++) {
    // determine rocket state by its speed:
    if (PartSys->sources[j].source.vy > 0) { // moving up, emit exhaust
      emitparticles = 1;
    }
    else if (PartSys->sources[j].source.vy < 0) { // falling down, standby time
      emitparticles = 0;
    }
    else { // speed is zero, explode!
      PartSys->sources[j].source.hue = hw_random16(); // random color
      PartSys->sources[j].source.sat = hw_random16(55) + 200;
      PartSys->sources[j].maxLife = 200;
      PartSys->sources[j].minLife = 100;
      PartSys->sources[j].source.ttl = hw_random16((2000 - ((uint32_t)SEGMENT.speed << 2))) + 550 - (SEGMENT.speed << 1); // standby time til next launch
      PartSys->sources[j].var = ((SEGMENT.intensity >> 4) + 5); // speed variation around vx,vy (+/- var)
      PartSys->sources[j].source.vy = -1; // set speed negative so it will emit no more particles after this explosion until relaunch
      #ifdef ESP8266
      emitparticles = hw_random16(SEGMENT.intensity >> 3) + (SEGMENT.intensity >> 3) + 5; // defines the size of the explosion
      #else
      emitparticles = hw_random16(SEGMENT.intensity >> 2) + (SEGMENT.intensity >> 2) + 5; // defines the size of the explosion
      #endif

      if (hw_random() & 1) { // 50% chance for circular explosion
        circularexplosion = true;
        speed = 2 + hw_random16(3) + ((SEGMENT.intensity >> 6));
        currentspeed = speed;
        angleincrement = 2730 + hw_random16(5461); // minimum 15° + random(30°)
        angle = hw_random16(); // random start angle
        baseangle = angle; // save base angle for modulation
        percircle = 0xFFFF / angleincrement + 1; // number of particles to make complete circles
        hueincrement = hw_random16() & 127; // &127 is equivalent to %128
        int circles = 1 + hw_random16(3) + ((SEGMENT.intensity >> 6));
        frequency = hw_random16() & 127; // modulation frequency (= "waves per circle"), x.4 fixed point
        emitparticles = percircle * circles;
        PartSys->sources[j].var = angle & 1; // 0 or 1 variation, angle is random
      }
    }
    uint32_t i;
    for (i = 0; i < emitparticles; i++) {
      if (circularexplosion) {
        int32_t sineMod = 0xEFFF + sin16_t((uint16_t)(((angle * frequency) >> 4) + baseangle)); // shifted to positive values
        currentspeed = (speed/2 + ((sineMod * speed) >> 16)) >> 1; // sine modulation on speed based on emit angle
        PartSys->angleEmit(PartSys->sources[j], angle, currentspeed); // note: compiler warnings can be ignored, variables are set just above
        counter++;
        if (counter > percircle) { // full circle completed, increase speed
          counter = 0;
          speed += 3 + ((SEGMENT.intensity >> 6)); // increase speed to form a second wave
          PartSys->sources[j].source.hue += hueincrement; // new color for next circle
          PartSys->sources[j].source.sat = 100 + hw_random16(156);
        }
        angle += angleincrement; // set angle for next particle
      }
      else { // random explosion or exhaust
        PartSys->sprayEmit(PartSys->sources[j]);
        if ((j % 3) == 0) {
          PartSys->sources[j].source.hue = hw_random16(); // random color for each particle (this is also true for exhaust, but that is white anyways)
        }
      }
    }
    if (i == 0) // no particles emitted, this rocket is falling
      PartSys->sources[j].source.y = 1000; // reset position so gravity wont pull it to the ground and bounce it (vy MUST stay negative until relaunch)
    circularexplosion = false; // reset for next rocket
  }
  if (SEGMENT.check3) { // fast speed, move particles twice
    for (uint32_t i = 0; i < PartSys->usedParticles; i++) {
      PartSys->particleMoveUpdate(PartSys->particles[i], PartSys->particleFlags[i], nullptr, nullptr);
    }
  }
  PartSys->update(); // update and render
}
#undef NUMBEROFSOURCES
static const char _data_FX_MODE_PARTICLEFIREWORKS[] PROGMEM = "PS Fireworks@Launches,Explosion Size,Fuse,Blur,Gravity,Cylinder,Ground,Fast;;!;2;pal=11,ix=50,c1=40,c2=0,c3=12";

/*
  Particle Volcano
  Particles are sprayed from below, spray moves back and forth if option is set
  Uses palette for particle color
  by DedeHai (Damian Schneider)
*/
#define NUMBEROFSOURCES 1
void mode_particlevolcano(void) {
  ParticleSystem2D *PartSys = nullptr;
  PSsettings2D volcanosettings;
  volcanosettings.asByte = 0b00000100; // PS settings for volcano movement: bounceX is enabled
  uint8_t numSprays; // note: so far only one tested but more is possible
  uint32_t i = 0;

  if (SEGMENT.call == 0) { // initialization
    if (!initParticleSystem2D(PartSys, NUMBEROFSOURCES)) // init, no additional data needed
      FX_FALLBACK_STATIC; // allocation failed or not 2D

    PartSys->setBounceY(true);
    PartSys->setGravity(); // enable with default gforce
    PartSys->setKillOutOfBounds(true); // out of bounds particles dont return (except on top, taken care of by gravity setting)
    PartSys->setMotionBlur(230); // anable motion blur

    numSprays = min(PartSys->numSources, (uint32_t)NUMBEROFSOURCES); // number of sprays
    for (i = 0; i < numSprays; i++) {
      PartSys->sources[i].source.hue = hw_random16();
      PartSys->sources[i].source.x = PartSys->maxX / (numSprays + 1) * (i + 1); // distribute evenly
      PartSys->sources[i].maxLife = 300; // lifetime in frames
      PartSys->sources[i].minLife = 250;
      PartSys->sources[i].sourceFlags.collide = true; // seeded particles will collide (if enabled)
      PartSys->sources[i].sourceFlags.perpetual = true; // source never dies
    }
  }
  else
    PartSys = reinterpret_cast<ParticleSystem2D *>(SEGENV.data); // if not first call, just set the pointer to the PS

  if (PartSys == nullptr)
    FX_FALLBACK_STATIC; // something went wrong, no data!

  numSprays = min(PartSys->numSources, (uint32_t)NUMBEROFSOURCES); // number of volcanoes

  // change source emitting color from time to time, emit one particle per spray
  if (SEGMENT.call % (11 - (SEGMENT.intensity / 25)) == 0) { // every nth frame, cycle color and emit particles (and update the sources)
    for (i = 0; i < numSprays; i++) {
      PartSys->sources[i].source.y = PS_P_RADIUS + 5; // reset to just above the lower edge that is allowed for bouncing particles, if zero, particles already 'bounce' at start and loose speed.
      PartSys->sources[i].source.vy = 0; //reset speed (so no extra particlesettin is required to keep the source 'afloat')
      PartSys->sources[i].source.hue++; // = hw_random16(); //change hue of spray source (note: random does not look good)
      PartSys->sources[i].source.vx = PartSys->sources[i].source.vx > 0 ? (SEGMENT.custom1 >> 2) : -(SEGMENT.custom1 >> 2); // set moving speed but keep the direction given by PS
      PartSys->sources[i].vy = SEGMENT.speed >> 2; // emitting speed (upwards)
      PartSys->sources[i].vx = 0;
      PartSys->sources[i].var = SEGMENT.custom3 >> 1; // emiting variation = nozzle size (custom 3 goes from 0-31)
      PartSys->sprayEmit(PartSys->sources[i]);
      PartSys->setWallHardness(255); // full hardness for source bounce
      PartSys->particleMoveUpdate(PartSys->sources[i].source, PartSys->sources[i].sourceFlags, &volcanosettings); //move the source
    }
  }

  // Particle System settings
  PartSys->updateSystem(); // update system properties (dimensions and data pointers)
  PartSys->setColorByAge(SEGMENT.check1);
  PartSys->setBounceX(SEGMENT.check2);
  PartSys->setWallHardness(SEGMENT.custom2);

  if (SEGMENT.check3) // collisions enabled
    PartSys->enableParticleCollisions(true, SEGMENT.custom2); // enable collisions and set particle collision hardness
  else
    PartSys->enableParticleCollisions(false);

  PartSys->update(); // update and render
}
#undef NUMBEROFSOURCES
static const char _data_FX_MODE_PARTICLEVOLCANO[] PROGMEM = "PS Volcano@Speed,Intensity,Move,Bounce,Spread,AgeColor,Walls,Collide;;!;2;pal=35,sx=100,ix=190,c1=0,c2=160,c3=6,o1=1";

/*
  Particle Fire
  realistic fire effect using particles. heat based and using perlin-noise for wind
  by DedeHai (Damian Schneider)
*/
void mode_particlefire(void) {
  ParticleSystem2D *PartSys = nullptr;
  uint32_t i; // index variable
  uint32_t numFlames; // number of flames: depends on fire width. for a fire width of 16 pixels, about 25-30 flames give good results

  if (SEGMENT.call == 0) { // initialization
    if (!initParticleSystem2D(PartSys, SEGMENT.vWidth(), 4)) //maximum number of source (PS may limit based on segment size); need 4 additional bytes for time keeping (uint32_t lastcall)
      FX_FALLBACK_STATIC; // allocation failed or not 2D
    SEGENV.aux0 = hw_random16(); // aux0 is wind position (index) in the perlin noise
  }
  else
    PartSys = reinterpret_cast<ParticleSystem2D *>(SEGENV.data); // if not first call, just set the pointer to the PS

  if (PartSys == nullptr)
    FX_FALLBACK_STATIC; // something went wrong, no data!

  PartSys->updateSystem(); // update system properties (dimensions and data pointers)
  PartSys->setWrapX(SEGMENT.check2);
  PartSys->setMotionBlur(SEGMENT.check1 * 170); // anable/disable motion blur
  PartSys->setSmearBlur(!SEGMENT.check1 * 60);  // enable smear blur if motion blur is not enabled

  uint32_t firespeed = max((uint8_t)100, SEGMENT.speed); //limit speed to 100 minimum, reduce frame rate to make it slower (slower speeds than 100 do not look nice)
  if (SEGMENT.speed < 100) { //slow, limit FPS
    uint32_t *lastcall = reinterpret_cast<uint32_t *>(PartSys->PSdataEnd);
    uint32_t period = strip.now - *lastcall;
    if (period < (uint32_t)map(SEGMENT.speed, 0, 99, 50, 10)) { // limit to 90FPS - 20FPS
      SEGMENT.call--; //skipping a frame, decrement the counter (on call0, this is never executed as lastcall is 0, so its fine to not check if >0)
      return; //do not update this frame
    }
    *lastcall = strip.now;
  }

  uint32_t spread = (PartSys->maxX >> 5) * (SEGMENT.custom3 + 1); //fire around segment center (in subpixel points)
  numFlames = min((uint32_t)PartSys->numSources, (4 + ((spread / PS_P_RADIUS) << 1))); // number of flames used depends on spread with, good value is (fire width in pixel) * 2
  uint32_t percycle = (numFlames * 2) / 3; // maximum number of particles emitted per cycle (TODO: for ESP826 maybe use flames/2)

  // update the flame sprays:
  for (i = 0; i < numFlames; i++) {
    if (SEGMENT.call & 1 && PartSys->sources[i].source.ttl > 0) { // every second frame
      PartSys->sources[i].source.ttl--;
    } else { // flame source is dead: initialize new flame: set properties of source
      PartSys->sources[i].source.x = (PartSys->maxX >> 1) - (spread >> 1) + hw_random(spread); // change flame position: distribute randomly on chosen width
      PartSys->sources[i].source.y = -(PS_P_RADIUS << 2); // set the source below the frame
      PartSys->sources[i].source.ttl = 20 + hw_random16((SEGMENT.custom1 * SEGMENT.custom1) >> 8) / (1 + (firespeed >> 5)); //'hotness' of fire, faster flames reduce the effect or flame height will scale too much with speed
      PartSys->sources[i].maxLife = hw_random16(SEGMENT.vHeight() >> 1) + 16; // defines flame height together with the vy speed, vy speed*maxlife/PS_P_RADIUS is the average flame height
      PartSys->sources[i].minLife = PartSys->sources[i].maxLife >> 1;
      PartSys->sources[i].vx = hw_random16(5) - 2; // emitting speed (sideways)
      PartSys->sources[i].vy = (SEGMENT.vHeight() >> 1) + (firespeed >> 4) + (SEGMENT.custom1 >> 4); // emitting speed (upwards)
      PartSys->sources[i].var = 2 + hw_random16(2 + (firespeed >> 4)); // speed variation around vx,vy (+/- var)
    }
  }

  if (SEGMENT.call % 3 == 0) { // update noise position and add wind
    SEGENV.aux0++; // position in the perlin noise matrix for wind generation
    if (SEGMENT.call % 10 == 0)
      SEGENV.aux1++; // move in noise y direction so noise does not repeat as often
    // add wind force to all particles
    int8_t windspeed = ((int16_t)(perlin8(SEGENV.aux0, SEGENV.aux1) - 127) * SEGMENT.custom2) >> 7;
    PartSys->applyForce(windspeed, 0);
  }
  SEGENV.step++;

  if (SEGMENT.check3) { //add turbulance (parameters and algorithm found by experimentation)
    if (SEGMENT.call % map(firespeed, 0, 255, 4, 15) == 0) {
      for (i = 0; i < PartSys->usedParticles; i++) {
        if (PartSys->particles[i].y < PartSys->maxY / 4) { // do not apply turbulance everywhere -> bottom quarter seems a good balance
          int32_t curl = ((int32_t)perlin8(PartSys->particles[i].x, PartSys->particles[i].y, SEGENV.step << 4) - 127);
          PartSys->particles[i].vx += (curl * (firespeed + 10)) >> 9;
        }
      }
    }
  }

  // emit faster sparks at first flame position, amount and speed mostly dependends on intensity
  if(hw_random8() < 10 + (SEGMENT.intensity >> 2)) {
    for (i = 0; i < PartSys->usedParticles; i++) {
      if (PartSys->particles[i].ttl == 0) { // find a dead particle
        PartSys->particles[i].ttl = hw_random16(SEGMENT.vHeight()) + 30;
        PartSys->particles[i].x = PartSys->sources[0].source.x;
        PartSys->particles[i].y = PartSys->sources[0].source.y;
        PartSys->particles[i].vx = PartSys->sources[0].source.vx;
        PartSys->particles[i].vy = (SEGMENT.vHeight() >> 1) + (firespeed >> 4) + ((30 + (SEGMENT.intensity >> 1) + SEGMENT.custom1) >> 4); // emitting speed (upwards)
        break; // emit only one particle
      }
    }
  }

  uint8_t j = hw_random16(); // start with a random flame (so each flame gets the chance to emit a particle if available particles is smaller than number of flames)
  for (i = 0; i < percycle; i++) {
    j = (j + 1) % numFlames;
    PartSys->flameEmit(PartSys->sources[j]);
  }

  PartSys->updateFire(SEGMENT.intensity); // update and render the fire
}
static const char _data_FX_MODE_PARTICLEFIRE[] PROGMEM = "PS Fire@Speed,Intensity,Flame Height,Wind,Spread,Smooth,Cylinder,Turbulence;;!;2;pal=35,sx=110,c1=110,c2=50,c3=31,o1=1";

/*
  PS Ballpit: particles falling down, user can enable these three options: X-wraparound, side bounce, ground bounce
  sliders control falling speed, intensity (number of particles spawned), inter-particle collision hardness (0 means no particle collisions) and render saturation
  this is quite versatile, can be made to look like rain or snow or confetti etc.
  Uses palette for particle color
  by DedeHai (Damian Schneider)
*/
void mode_particlepit(void) {
  ParticleSystem2D *PartSys = nullptr;

  if (SEGMENT.call == 0) { // initialization
    if (!initParticleSystem2D(PartSys, 0, 0, true, false)) // init
      FX_FALLBACK_STATIC; // allocation failed or not 2D
    PartSys->setKillOutOfBounds(true);
    PartSys->setGravity(); // enable with default gravity
    PartSys->setUsedParticles(170); // use 75% of available particles
  }
  else
    PartSys = reinterpret_cast<ParticleSystem2D *>(SEGENV.data); // if not first call, just set the pointer to the PS
  if (PartSys == nullptr)
    FX_FALLBACK_STATIC; // something went wrong, no data!

  PartSys->updateSystem(); // update system properties (dimensions and data pointers)

  PartSys->setWrapX(SEGMENT.check1);
  PartSys->setBounceX(SEGMENT.check2);
  PartSys->setBounceY(SEGMENT.check3);
  PartSys->setWallHardness(min(SEGMENT.custom2, (uint8_t)150)); // limit to 100 min (if collisions are disabled, still want bouncy)
  if (SEGMENT.custom2 > 0)
    PartSys->enableParticleCollisions(true, SEGMENT.custom2); // enable collisions and set particle collision hardness
  else
    PartSys->enableParticleCollisions(false);

  uint32_t i;
  if (SEGMENT.call % (128 - (SEGMENT.intensity >> 1)) == 0 && SEGMENT.intensity > 0) { // every nth frame emit particles, stop emitting if set to zero
    for (i = 0; i < PartSys->usedParticles; i++) { // emit particles
      if (PartSys->particles[i].ttl == 0) { // find a dead particle
        // emit particle at random position over the top of the matrix (random16 is not random enough)
        PartSys->particles[i].ttl = 1500 - (SEGMENT.speed << 2) + hw_random16(500); // if speed is higher, make them die sooner
        PartSys->particles[i].x = hw_random(PartSys->maxX); //random(PartSys->maxX >> 1) + (PartSys->maxX >> 2);
        PartSys->particles[i].y = (PartSys->maxY << 1); // particles appear somewhere above the matrix, maximum is double the height
        PartSys->particles[i].vx = (int16_t)hw_random16(SEGMENT.speed >> 1) - (SEGMENT.speed >> 2); // side speed is +/-
        PartSys->particles[i].vy = map(SEGMENT.speed, 0, 255, -5, -100); // downward speed
        PartSys->particles[i].hue = hw_random16(); // set random color
        PartSys->particleFlags[i].collide = true; // enable collision for particle
        PartSys->particles[i].sat = ((SEGMENT.custom3) << 3) + 7;
        // set particle size
        if (SEGMENT.custom1 == 255) {
          PartSys->perParticleSize = true;
          PartSys->advPartProps[i].size = hw_random16(SEGMENT.custom1); // set each particle to random size
        } else {
          PartSys->setParticleSize(SEGMENT.custom1); // set global size
          PartSys->advPartProps[i].size = SEGMENT.custom1; // also set individual size for consistency
        }
        break; // emit only one particle per round
      }
    }
  }

  uint32_t frictioncoefficient = 1 + SEGMENT.check1; //need more friction if wrapX is set, see below note
  if (SEGMENT.speed < 50) // for low speeds, apply more friction
    frictioncoefficient = 50 - SEGMENT.speed;

  if (SEGMENT.call % 6 == 0)// (3 + max(3, (SEGMENT.speed >> 2))) == 0) // note: if friction is too low, hard particles uncontrollably 'wander' left and right if wrapX is enabled
    PartSys->applyFriction(frictioncoefficient);

  PartSys->update(); // update and render
}
static const char _data_FX_MODE_PARTICLEPIT[] PROGMEM = "PS Ballpit@Speed,Intensity,Size,Hardness,Saturation,Cylinder,Walls,Ground;;!;2;pal=11,sx=100,ix=220,c1=70,c2=180,c3=31,o3=1";

/*
  Particle Waterfall
  Uses palette for particle color, spray source at top emitting particles, many config options
  by DedeHai (Damian Schneider)
*/
void mode_particlewaterfall(void) {
  ParticleSystem2D *PartSys = nullptr;
  uint8_t numSprays;
  uint32_t i = 0;

  if (SEGMENT.call == 0) { // initialization
    if (!initParticleSystem2D(PartSys, 12)) // init, request 12 sources, no additional data needed
      FX_FALLBACK_STATIC; // allocation failed or not 2D

    PartSys->setGravity();  // enable with default gforce
    PartSys->setKillOutOfBounds(true); // out of bounds particles dont return (except on top, taken care of by gravity setting)
    PartSys->setMotionBlur(190); // anable motion blur
    PartSys->setSmearBlur(30); // enable 2D blurring (smearing)
    for (i = 0; i < PartSys->numSources; i++) {
      PartSys->sources[i].source.hue = i*90;
      PartSys->sources[i].sourceFlags.collide = true; // seeded particles will collide
    #ifdef ESP8266
      PartSys->sources[i].maxLife = 250; // lifetime in frames (ESP8266 has less particles, make them short lived to keep the water flowing)
      PartSys->sources[i].minLife = 100;
    #else
      PartSys->sources[i].maxLife = 400; // lifetime in frames
      PartSys->sources[i].minLife = 150;
    #endif
    }
  }
  else
    PartSys = reinterpret_cast<ParticleSystem2D *>(SEGENV.data); // if not first call, just set the pointer to the PS
  if (PartSys == nullptr)
    FX_FALLBACK_STATIC; // something went wrong, no data!

  // Particle System settings
  PartSys->updateSystem(); // update system properties (dimensions and data pointers)
  PartSys->setWrapX(SEGMENT.check1);   // cylinder
  PartSys->setBounceX(SEGMENT.check2); // walls
  PartSys->setBounceY(SEGMENT.check3); // ground
  PartSys->setWallHardness(SEGMENT.custom2);
  numSprays = min((int32_t)PartSys->numSources, max(PartSys->maxXpixel / 6, (int32_t)2)); // number of sprays depends on segment width
  if (SEGMENT.custom2 > 0) // collisions enabled
    PartSys->enableParticleCollisions(true, SEGMENT.custom2); // enable collisions and set particle collision hardness
  else {
    PartSys->enableParticleCollisions(false);
    PartSys->setWallHardness(120); // set hardness (for ground bounce) to fixed value if not using collisions
  }

  for (i = 0; i < numSprays; i++) {
      PartSys->sources[i].source.hue += 1 + hw_random16(SEGMENT.custom1>>1); // change hue of spray source
  }

  if (SEGMENT.call % (12 - (SEGMENT.intensity >> 5)) == 0 && SEGMENT.intensity > 0) { // every nth frame, emit particles, do not emit if intensity is zero
    for (i = 0; i < numSprays; i++) {
      PartSys->sources[i].vy = -SEGMENT.speed >> 3; // emitting speed, down
      //PartSys->sources[i].source.x = map(SEGMENT.custom3, 0, 31, 0, (PartSys->maxXpixel - numSprays * 2) * PS_P_RADIUS) + i * PS_P_RADIUS * 2; // emitter position
      PartSys->sources[i].source.x = map(SEGMENT.custom3, 0, 31, 0, (PartSys->maxXpixel - numSprays) * PS_P_RADIUS) + i * PS_P_RADIUS * 2; // emitter position
      PartSys->sources[i].source.y = PartSys->maxY + (PS_P_RADIUS * ((i<<2) + 4)); // source y position, few pixels above the top to increase spreading before entering the matrix
      PartSys->sources[i].var = (SEGMENT.custom1 >> 3); // emiting variation 0-32
      PartSys->sprayEmit(PartSys->sources[i]);
    }
  }

  if (SEGMENT.call % 20 == 0)
    PartSys->applyFriction(1); // add just a tiny amount of friction to help smooth things

  PartSys->update();   // update and render
}
static const char _data_FX_MODE_PARTICLEWATERFALL[] PROGMEM = "PS Waterfall@Speed,Intensity,Variation,Collide,Position,Cylinder,Walls,Ground;;!;2;pal=9,sx=15,ix=200,c1=32,c2=160,o3=1";

/*
  Particle Box, applies gravity to particles in either a random direction or random but only downwards (sloshing)
  Uses palette for particle color
  by DedeHai (Damian Schneider)
*/
void mode_particlebox(void) {
  ParticleSystem2D *PartSys = nullptr;
  uint32_t i;

  if (SEGMENT.call == 0) { // initialization
    if (!initParticleSystem2D(PartSys, 1, 0, true)) // init
      FX_FALLBACK_STATIC; // allocation failed or not 2D
    PartSys->setBounceX(true);
    PartSys->setBounceY(true);
    SEGENV.aux0 = hw_random16(); // position in perlin noise
  }
  else
    PartSys = reinterpret_cast<ParticleSystem2D *>(SEGENV.data); // if not first call, just set the pointer to the PS

  if (PartSys == nullptr)
    FX_FALLBACK_STATIC; // something went wrong, no data!

  PartSys->updateSystem(); // update system properties (dimensions and data pointers)
  PartSys->setWallHardness(min(SEGMENT.custom2, (uint8_t)200)); // wall hardness is 200 or more
  PartSys->enableParticleCollisions(true, max(2, (int)SEGMENT.custom2)); // enable collisions and set particle collision hardness
  int maxParticleSize = min(((SEGMENT.vWidth() * SEGMENT.vHeight()) >> 2), 255U); // max particle size based on matrix size
  unsigned currentParticleSize = map(SEGMENT.custom3, 0, 31, 0, maxParticleSize);
  PartSys->setUsedParticles(map(SEGMENT.intensity, 0, 255, 2, 153) / (1 + (currentParticleSize >> 4))); // 1% - 60%, reduce if using larger size
  if (SEGMENT.custom3 < 31)
    PartSys->setParticleSize(currentParticleSize); // set global size if not max (resets perParticleSize)
  else
    PartSys->perParticleSize = true; // per particle size, uses advPartProps.size (randomized below)

  // add in new particles if amount has changed
  for (i = 0; i < PartSys->usedParticles; i++) {
    if (PartSys->particles[i].ttl < 260) { // initialize dead particles
      PartSys->particles[i].ttl = 260; // full brigthness
      PartSys->particles[i].x = hw_random16(PartSys->maxX);
      PartSys->particles[i].y = hw_random16(PartSys->maxY);
      PartSys->particles[i].hue = hw_random8(); // make it colorful
      PartSys->particleFlags[i].perpetual = true; // never die
      PartSys->particleFlags[i].collide = true; // all particles colllide
      PartSys->advPartProps[i].size = hw_random8(maxParticleSize); // random size, used only if size is set to max (SEGMENT.custom3=31)
      break; // only spawn one particle per frame for less chaotic transitions
    }
  }

  if (SEGMENT.call % (((255 - SEGMENT.speed) >> 6) + 1) == 0 && SEGMENT.speed > 0) { // how often the force is applied depends on speed setting
    int32_t xgravity;
    int32_t ygravity;
    int32_t increment = (SEGMENT.speed >> 6) + 1;

    if (SEGMENT.check2) { // washing machine
      int speed = tristate_square8(strip.now >> 7, 90, 15) / ((400 - SEGMENT.speed) >> 3);
      SEGENV.aux0 += speed;
      if (speed == 0) SEGENV.aux0 = 190; //down (= 270°)
    }
    else
      SEGENV.aux0 -= increment;

    if (SEGMENT.check1) { // random, use perlin noise
      xgravity = ((int16_t)perlin8(SEGENV.aux0) - 127);
      ygravity = ((int16_t)perlin8(SEGENV.aux0 + 10000) - 127);
      // scale the gravity force
      xgravity = (xgravity * SEGMENT.custom1) / 128;
      ygravity = (ygravity * SEGMENT.custom1) / 128;
    }
    else { // go in a circle
      xgravity = ((int32_t)(SEGMENT.custom1) * cos16_t(SEGENV.aux0 << 8)) / 0xFFFF;
      ygravity = ((int32_t)(SEGMENT.custom1) * sin16_t(SEGENV.aux0 << 8)) / 0xFFFF;
    }
    if (SEGMENT.check3) { // sloshing, y force is always downwards
      if (ygravity > 0)
        ygravity = -ygravity;
    }

    PartSys->applyForce(xgravity, ygravity);
  }

  if ((SEGMENT.call & 0x0F) == 0) // every 16th frame
    PartSys->applyFriction(1);

  PartSys->update();   // update and render
}
static const char _data_FX_MODE_PARTICLEBOX[] PROGMEM = "PS Box@!,Particles,Tilt,Hardness,Size,Random,Washing Machine,Sloshing;;!;2;pal=53,ix=50,c3=1,o1=1";

/*
  Fuzzy Noise: Perlin noise 'gravity' mapping as in particles on 'noise hills' viewed from above
  calculates slope gradient at the particle positions and applies 'downhill' force, resulting in a fuzzy perlin noise display
  by DedeHai (Damian Schneider)
*/
void mode_particleperlin(void) {
  ParticleSystem2D *PartSys = nullptr;
  uint32_t i;

  if (SEGMENT.call == 0) { // initialization
    if (!initParticleSystem2D(PartSys, 1, 0, true)) // init with 1 source and advanced properties
      FX_FALLBACK_STATIC; // allocation failed or not 2D

    PartSys->setKillOutOfBounds(true); // should never happen, but lets make sure there are no stray particles
    PartSys->setMotionBlur(230); // anable motion blur
    PartSys->setBounceY(true);
    SEGENV.aux0 = rand();
  }
  else
    PartSys = reinterpret_cast<ParticleSystem2D *>(SEGENV.data); // if not first call, just set the pointer to the PS

  if (PartSys == nullptr)
    FX_FALLBACK_STATIC; // something went wrong, no data!

  PartSys->updateSystem(); // update system properties (dimensions and data pointers)
  PartSys->setWrapX(SEGMENT.check1);
  PartSys->setBounceX(!SEGMENT.check1);
  PartSys->setWallHardness(SEGMENT.custom1); // wall hardness
  PartSys->enableParticleCollisions(SEGMENT.check3, SEGMENT.custom1); // enable collisions and set particle collision hardness
  PartSys->setUsedParticles(map(SEGMENT.intensity, 0, 255, 25, 128)); // min is 10%, max is 50%
  PartSys->setSmearBlur(SEGMENT.check2 * 15); // enable 2D blurring (smearing)

  // apply 'gravity' from a 2D perlin noise map
  SEGENV.aux0 += 1 + (SEGMENT.speed >> 5); // noise z-position
  // update position in noise
  for (i = 0; i < PartSys->usedParticles; i++) {
    if (PartSys->particles[i].ttl == 0) { // revive dead particles (do not keep them alive forever, they can clump up, need to reseed)
      PartSys->particles[i].ttl = hw_random16(500) + 200;
      PartSys->particles[i].x = hw_random(PartSys->maxX);
      PartSys->particles[i].y = hw_random(PartSys->maxY);
      PartSys->particleFlags[i].collide = true; // particle colllides
    }
    uint32_t scale = 16 - ((31 - SEGMENT.custom3) >> 1);
    uint16_t xnoise = PartSys->particles[i].x / scale; // position in perlin noise, scaled by slider
    uint16_t ynoise = PartSys->particles[i].y / scale;
    int16_t baseheight = perlin8(xnoise, ynoise, SEGENV.aux0); // noise value at particle position
    PartSys->particles[i].hue = baseheight; // color particles to perlin noise value
    if (SEGMENT.call % 8 == 0) { // do not apply the force every frame, is too chaotic
      int8_t xslope = (baseheight + (int16_t)perlin8(xnoise - 10, ynoise, SEGENV.aux0));
      int8_t yslope = (baseheight + (int16_t)perlin8(xnoise, ynoise - 10, SEGENV.aux0));
      PartSys->applyForce(i, xslope, yslope);
    }
  }

  if (SEGMENT.call % (16 - (SEGMENT.custom2 >> 4)) == 0)
    PartSys->applyFriction(2);

  PartSys->update(); // update and render
}
static const char _data_FX_MODE_PARTICLEPERLIN[] PROGMEM = "PS Fuzzy Noise@Speed,Particles,Bounce,Friction,Scale,Cylinder,Smear,Collide;;!;2;pal=64,sx=50,ix=200,c1=130,c2=30,c3=5";

/*
  Particle smashing down like meteors and exploding as they hit the ground, has many parameters to play with
  by DedeHai (Damian Schneider)
*/
#define NUMBEROFSOURCES 8
void mode_particleimpact(void) {
  ParticleSystem2D *PartSys = nullptr;
  uint32_t numMeteors;
  PSsettings2D meteorsettings;
  meteorsettings.asByte = 0b00101000; // PS settings for meteors: bounceY and gravity enabled

  if (SEGMENT.call == 0) { // initialization
    if (!initParticleSystem2D(PartSys, NUMBEROFSOURCES)) // init, no additional data needed
      FX_FALLBACK_STATIC; // allocation failed or not 2D
    PartSys->setKillOutOfBounds(true);
    PartSys->setGravity(); // enable default gravity
    PartSys->setBounceY(true); // always use ground bounce
    PartSys->setWallRoughness(220); // high roughness
    numMeteors = min(PartSys->numSources, (uint32_t)NUMBEROFSOURCES);
    for (uint32_t i = 0; i < numMeteors; i++) {
      PartSys->sources[i].source.ttl = hw_random16(10 * i); // set initial delay for meteors
      PartSys->sources[i].source.vy = 10; // at positive speeds, no particles are emitted and if particle dies, it will be relaunched
    }
  }
  else
    PartSys = reinterpret_cast<ParticleSystem2D *>(SEGENV.data); // if not first call, just set the pointer to the PS

  if (PartSys == nullptr)
    FX_FALLBACK_STATIC; // something went wrong, no data!

  // Particle System settings
  PartSys->updateSystem(); // update system properties (dimensions and data pointers)
  PartSys->setWrapX(SEGMENT.check1);
  PartSys->setBounceX(SEGMENT.check2);
  PartSys->setMotionBlur(SEGMENT.custom3<<3);
  uint8_t hardness = map(SEGMENT.custom2, 0, 255, PS_P_MINSURFACEHARDNESS - 2, 255);
  PartSys->setWallHardness(hardness);
  PartSys->enableParticleCollisions(SEGMENT.check3, hardness); // enable collisions and set particle collision hardness
  numMeteors = min(PartSys->numSources, (uint32_t)NUMBEROFSOURCES);
  uint32_t emitparticles; // number of particles to emit for each rocket's state

  for (uint32_t i = 0; i < numMeteors; i++) {
    // determine meteor state by its speed:
    if ( PartSys->sources[i].source.vy < 0) // moving down, emit sparks
      emitparticles = 1;
    else if ( PartSys->sources[i].source.vy > 0) // moving up means meteor is on 'standby'
      emitparticles = 0;
    else { // speed is zero, explode!
      PartSys->sources[i].source.vy = 10; // set source speed positive so it goes into timeout and launches again
      emitparticles = map(SEGMENT.intensity, 0, 255, 10, hw_random16(PartSys->usedParticles>>2)); // defines the size of the explosion
    }
    for (int e = emitparticles; e > 0; e--) {
        PartSys->sprayEmit(PartSys->sources[i]);
    }
  }

  // update the meteors, set the speed state
  for (uint32_t i = 0; i < numMeteors; i++) {
    if (PartSys->sources[i].source.ttl) {
      PartSys->sources[i].source.ttl--; // note: this saves an if statement, but moving down particles age twice
      if (PartSys->sources[i].source.vy < 0) { // move down
        PartSys->applyGravity(PartSys->sources[i].source);
        PartSys->particleMoveUpdate(PartSys->sources[i].source, PartSys->sources[i].sourceFlags, &meteorsettings);

        // if source reaches the bottom, set speed to 0 so it will explode on next function call (handled above)
        if (PartSys->sources[i].source.y < PS_P_RADIUS<<1) { // reached the bottom pixel on its way down
          PartSys->sources[i].source.vy = 0; // set speed zero so it will explode
          PartSys->sources[i].source.vx = 0;
          PartSys->sources[i].sourceFlags.collide = true;
          #ifdef ESP8266
          PartSys->sources[i].maxLife = 900;
          PartSys->sources[i].minLife = 100;
          #else
          PartSys->sources[i].maxLife = 1250;
          PartSys->sources[i].minLife = 250;
          #endif
          PartSys->sources[i].source.ttl = hw_random16((768 - (SEGMENT.speed << 1))) + 40; // standby time til next launch (in frames)
          PartSys->sources[i].vy = (SEGMENT.custom1 >> 2);  // emitting speed y
          PartSys->sources[i].var = (SEGMENT.custom1 >> 2); // speed variation around vx,vy (+/- var)
        }
      }
    }
    else if (PartSys->sources[i].source.vy > 0) {  // meteor is exploded and time is up (ttl==0 and positive speed), relaunch it
      // reinitialize meteor
      PartSys->sources[i].source.y = PartSys->maxY + (PS_P_RADIUS << 2); // start 4 pixels above the top
      PartSys->sources[i].source.x = hw_random(PartSys->maxX);
      PartSys->sources[i].source.vy = -hw_random16(30) - 30; // meteor downward speed
      PartSys->sources[i].source.vx = hw_random16(50) - 25; // TODO: make this dependent on position so they do not move out of frame
      PartSys->sources[i].source.hue = hw_random16(); // random color
      PartSys->sources[i].source.ttl = 500; // long life, will explode at bottom
      PartSys->sources[i].sourceFlags.collide = false; // trail particles will not collide
      PartSys->sources[i].maxLife = 300; // spark particle life
      PartSys->sources[i].minLife = 100;
      PartSys->sources[i].vy = -9; // emitting speed (down)
      PartSys->sources[i].var = 3; // speed variation around vx,vy (+/- var)
    }
  }

  for (uint32_t i = 0; i < PartSys->usedParticles; i++) {
    if (PartSys->particles[i].ttl > 5) PartSys->particles[i].ttl -= 5; //ttl is linked to brightness, this allows to use higher brightness but still a short spark lifespan
  }

  PartSys->update(); // update and render
}
#undef NUMBEROFSOURCES
static const char _data_FX_MODE_PARTICLEIMPACT[] PROGMEM = "PS Impact@Launches,!,Force,Hardness,Blur,Cylinder,Walls,Collide;;!;2;pal=0,sx=32,ix=85,c1=70,c2=130,c3=0,o3=1";

/*
  Particle Attractor, a particle attractor sits in the matrix center, a spray bounces around and seeds particles
  uses inverse square law like in planetary motion
  Uses palette for particle color
  by DedeHai (Damian Schneider)
*/
void mode_particleattractor(void) {
  ParticleSystem2D *PartSys = nullptr;
  PSsettings2D sourcesettings;
  sourcesettings.asByte = 0b00001100; // PS settings for bounceY, bounceY used for source movement (it always bounces whereas particles do not)
  PSparticleFlags attractorFlags;
  attractorFlags.asByte = 0; // no flags set
  PSparticle *attractor; // particle pointer to the attractor
  if (SEGMENT.call == 0) { // initialization
    if (!initParticleSystem2D(PartSys, 1, sizeof(PSparticle), true)) // init using 1 source and advanced particle settings
      FX_FALLBACK_STATIC; // allocation failed or not 2D
    PartSys->sources[0].source.hue = hw_random16();
    PartSys->sources[0].source.vx = -7; // will collied with wall and get random bounce direction
    PartSys->sources[0].sourceFlags.collide = true; // seeded particles will collide
    PartSys->sources[0].sourceFlags.perpetual = true; //source does not age
    #ifdef ESP8266
    PartSys->sources[0].maxLife = 200; // lifetime in frames (ESP8266 has less particles)
    PartSys->sources[0].minLife = 30;
    #else
    PartSys->sources[0].maxLife = 350; // lifetime in frames
    PartSys->sources[0].minLife = 50;
    #endif
    PartSys->sources[0].var = 4; // emiting variation
    PartSys->setWallHardness(255);  //bounce forever
    PartSys->setWallRoughness(200); //randomize wall bounce
  }
  else {
    PartSys = reinterpret_cast<ParticleSystem2D *>(SEGENV.data); // if not first call, just set the pointer to the PS
  }

  if (PartSys == nullptr)
    FX_FALLBACK_STATIC; // something went wrong, no data!

  // Particle System settings
  PartSys->updateSystem(); // update system properties (dimensions and data pointers)
  PartSys->setColorByAge(SEGMENT.check1);
  PartSys->setParticleSize(SEGMENT.custom1 >> 1); //set size globally
  PartSys->setUsedParticles(map(SEGMENT.intensity, 0, 255, 25, 190));
  attractor = reinterpret_cast<PSparticle *>(PartSys->PSdataEnd);
  // set attractor properties
  attractor->ttl = 100; // never dies
  if (SEGMENT.check2) {
    if ((SEGMENT.call % 3) == 0) // move slowly
      PartSys->particleMoveUpdate(*attractor, attractorFlags, &sourcesettings); // move the attractor
  }
  else {
    attractor->x = PartSys->maxX >> 1; // set to center
    attractor->y = PartSys->maxY >> 1;
  }
  if (SEGMENT.call == 0) {
    attractor->vx = PartSys->sources[0].source.vy; // set to spray movemement but reverse x and y
    attractor->vy = PartSys->sources[0].source.vx;
  }

  if (SEGMENT.custom2 > 0) // collisions enabled
    PartSys->enableParticleCollisions(true, map(SEGMENT.custom2, 1, 255, 120, 255)); // enable collisions and set particle collision hardness
  else
    PartSys->enableParticleCollisions(false);

  if (SEGMENT.call % 5 == 0)
    PartSys->sources[0].source.hue++;

  SEGENV.aux0 += 256; // emitting angle, one full turn in 255 frames (0xFFFF is 360°)
  if (SEGMENT.call % 2 == 0) // alternate direction of emit
    PartSys->angleEmit(PartSys->sources[0], SEGENV.aux0, 12);
  else
    PartSys->angleEmit(PartSys->sources[0], SEGENV.aux0 + 0x7FFF, 12); // emit at 180° as well
  // apply force
  uint32_t strength = SEGMENT.speed;
  um_data_t *um_data;
  if (UsermodManager::getUMData(&um_data, USERMOD_ID_AUDIOREACTIVE)) { // AR active, do not use simulated data
    uint32_t volumeSmth = (uint32_t)(*(float*) um_data->u_data[0]); // 0-255
    strength = (SEGMENT.speed * volumeSmth) >> 8;
  }
  for (uint32_t i = 0; i < PartSys->usedParticles; i++) {
    PartSys->pointAttractor(i, *attractor, strength, SEGMENT.check3);
  }


  if (SEGMENT.call % (33 - SEGMENT.custom3) == 0)
    PartSys->applyFriction(2);
  PartSys->particleMoveUpdate(PartSys->sources[0].source, PartSys->sources[0].sourceFlags, &sourcesettings); // move the source
  PartSys->update(); // update and render
}
//static const char _data_FX_MODE_PARTICLEATTRACTOR[] PROGMEM = "PS Attractor@Mass,Particles,Size,Collide,Friction,AgeColor,Move,Swallow;;!;2;pal=9,sx=100,ix=82,c1=1,c2=0";
static const char _data_FX_MODE_PARTICLEATTRACTOR[] PROGMEM = "PS Attractor@Mass,Particles,Size,Collide,Friction,AgeColor,Move,Swallow;;!;2;pal=9,sx=100,ix=82,c1=2,c2=0";

/*
  Particle Spray, just a particle spray with many parameters
  Uses palette for particle color
  by DedeHai (Damian Schneider)
*/
void mode_particlespray(void) {
  ParticleSystem2D *PartSys = nullptr;
  const uint8_t hardness = 200; // collision hardness is fixed

  if (SEGMENT.call == 0) { // initialization
    if (!initParticleSystem2D(PartSys, 1)) // init, no additional data needed
      FX_FALLBACK_STATIC; // allocation failed or not 2D
    PartSys->setKillOutOfBounds(true); // out of bounds particles dont return (except on top, taken care of by gravity setting)
    PartSys->setBounceY(true);
    PartSys->setMotionBlur(200); // anable motion blur
    PartSys->setSmearBlur(10); // anable motion blur
    PartSys->sources[0].source.hue = hw_random16();
    PartSys->sources[0].sourceFlags.collide = true; // seeded particles will collide (if enabled)
    PartSys->sources[0].var = 3;
  }
  else
    PartSys = reinterpret_cast<ParticleSystem2D *>(SEGENV.data); // if not first call, just set the pointer to the PS

  if (PartSys == nullptr)
    FX_FALLBACK_STATIC; // something went wrong, no data!

  // Particle System settings
  PartSys->updateSystem(); // update system properties (dimensions and data pointers)
  PartSys->setBounceX(!SEGMENT.check2);
  PartSys->setWrapX(SEGMENT.check2);
  PartSys->setWallHardness(hardness);
  PartSys->setGravity(8 * SEGMENT.check1); // enable gravity if checked (8 is default strength)
  //numSprays = min(PartSys->numSources, (uint8_t)1); // number of sprays

  if (SEGMENT.check3) // collisions enabled
    PartSys->enableParticleCollisions(true, hardness); // enable collisions and set particle collision hardness
  else
    PartSys->enableParticleCollisions(false);

  //position according to sliders
  PartSys->sources[0].source.x = map(SEGMENT.custom1, 0, 255, 0, PartSys->maxX);
  PartSys->sources[0].source.y = map(SEGMENT.custom2, 0, 255, 0, PartSys->maxY);
  uint16_t angle = (256 - (((int32_t)SEGMENT.custom3 + 1) << 3)) << 8;

  um_data_t *um_data;
  if (UsermodManager::getUMData(&um_data, USERMOD_ID_AUDIOREACTIVE)) { // get AR data, do not use simulated data
    uint32_t volumeSmth  = (uint8_t)(*(float*)   um_data->u_data[0]); //0 to 255
    uint32_t volumeRaw    = *(int16_t*)um_data->u_data[1]; //0 to 255
    PartSys->sources[0].minLife = 30;

    if (SEGMENT.call % 20 == 0 || SEGMENT.call % (11 - volumeSmth / 25) == 0) { // defines interval of particle emit
      PartSys->sources[0].maxLife = (volumeSmth >> 1) + (SEGMENT.intensity >> 1); // lifetime in frames
      PartSys->sources[0].var = 1 + ((volumeRaw * SEGMENT.speed)  >> 12);
      uint32_t emitspeed = (SEGMENT.speed >> 2) + (volumeRaw >> 3);
      PartSys->sources[0].source.hue += volumeSmth/30;
      PartSys->angleEmit(PartSys->sources[0], angle, emitspeed);
    }
  }
  else { //no AR data, fall back to normal mode
    // change source properties
    if (SEGMENT.call % (11 - (SEGMENT.intensity / 25)) == 0) { // every nth frame, cycle color and emit particles
      PartSys->sources[0].maxLife = 300 + SEGMENT.intensity; // lifetime in frames
      PartSys->sources[0].minLife = 150 + SEGMENT.intensity;
      PartSys->sources[0].source.hue++; // = hw_random16(); //change hue of spray source
      PartSys->angleEmit(PartSys->sources[0], angle, SEGMENT.speed >> 2);
    }
  }

  PartSys->update(); // update and render
}
static const char _data_FX_MODE_PARTICLESPRAY[] PROGMEM = "PS Spray@Speed,!,Left/Right,Up/Down,Angle,Gravity,Cylinder/Square,Collide;;!;2v;pal=0,sx=150,ix=150,c1=220,c2=30,c3=21";


/*
  Particle base Graphical Equalizer
  Uses palette for particle color
  by DedeHai (Damian Schneider)
*/
void mode_particleGEQ(void) {
  ParticleSystem2D *PartSys = nullptr;

  if (SEGMENT.call == 0) { // initialization
    if (!initParticleSystem2D(PartSys, 1))
      FX_FALLBACK_STATIC; // allocation failed or not 2D
    PartSys->setKillOutOfBounds(true);
    PartSys->setUsedParticles(170); // use 2/3 of available particles
  }
  else
    PartSys = reinterpret_cast<ParticleSystem2D *>(SEGENV.data); // if not first call, just set the pointer to the PS
  if (PartSys == nullptr)
    FX_FALLBACK_STATIC; // something went wrong, no data!

  uint32_t i;
  // set particle system properties
  PartSys->updateSystem(); // update system properties (dimensions and data pointers)
  PartSys->setWrapX(SEGMENT.check1);
  PartSys->setBounceX(SEGMENT.check2);
  PartSys->setBounceY(SEGMENT.check3);
  //PartSys->enableParticleCollisions(false);
  PartSys->setWallHardness(SEGMENT.custom2);
  PartSys->setGravity(SEGMENT.custom3 << 2); // set gravity strength

  um_data_t *um_data = getAudioData();
  uint8_t *fftResult = (uint8_t *)um_data->u_data[2]; // 16 bins with FFT data, log mapped already, each band contains frequency amplitude 0-255

  //map the bands into 16 positions on x axis, emit some particles according to frequency loudness
  i = 0;
  uint32_t binwidth = (PartSys->maxX + 1)>>4; //emit poisition variation for one bin (+/-) is equal to width/16 (for 16 bins)
  uint32_t threshold = 300 - SEGMENT.intensity;
  uint32_t emitparticles = 0;

  for (uint32_t bin = 0; bin < 16; bin++) {
    uint32_t xposition = binwidth*bin + (binwidth>>1); // emit position according to frequency band
    uint8_t emitspeed = ((uint32_t)fftResult[bin] * (uint32_t)SEGMENT.speed) >> 9; // emit speed according to loudness of band (127 max!)
    emitparticles = 0;

    if (fftResult[bin] > threshold) {
      emitparticles = 1;// + (fftResult[bin]>>6);
    }
    else if (fftResult[bin] > 0) { // band has low volue
      uint32_t restvolume = ((threshold - fftResult[bin])>>2) + 2;
      if (hw_random16() % restvolume == 0)
        emitparticles = 1;
    }

    while (i < PartSys->usedParticles && emitparticles > 0) { // emit particles if there are any left, low frequencies take priority
      if (PartSys->particles[i].ttl == 0) { // find a dead particle
        //set particle properties TODO: could also use the spray...
        PartSys->particles[i].ttl = 20 + map(SEGMENT.intensity, 0,255, emitspeed>>1, emitspeed + hw_random16(emitspeed)) ; // set particle alive, particle lifespan is in number of frames
        PartSys->particles[i].x = xposition + hw_random16(binwidth) - (binwidth>>1); // position randomly, deviating half a bin width
        PartSys->particles[i].y = 0; // start at the bottom
        PartSys->particles[i].vx = hw_random16(SEGMENT.custom1>>1)-(SEGMENT.custom1>>2) ; //x-speed variation: +/- custom1/4
        PartSys->particles[i].vy = emitspeed;
        PartSys->particles[i].hue = (bin<<4) + hw_random16(17) - 8; // color from palette according to bin
        emitparticles--;
      }
      i++;
    }
  }

  PartSys->update(); // update and render
}

static const char _data_FX_MODE_PARTICLEGEQ[] PROGMEM = "PS GEQ 2D@Speed,Intensity,Diverge,Bounce,Gravity,Cylinder,Walls,Floor;;!;2f;pal=0,sx=155,ix=200,c1=0";

/*
  Particle rotating GEQ
  Particles sprayed from center with rotating spray
  Uses palette for particle color
  by DedeHai (Damian Schneider)
*/
#define NUMBEROFSOURCES 16
void mode_particlecenterGEQ(void) {
  ParticleSystem2D *PartSys = nullptr;
  uint8_t numSprays;
  uint32_t i;

  if (SEGMENT.call == 0) { // initialization
    if (!initParticleSystem2D(PartSys, NUMBEROFSOURCES))  // init, request 16 sources
      FX_FALLBACK_STATIC; // allocation failed or not 2D

    numSprays = min(PartSys->numSources, (uint32_t)NUMBEROFSOURCES);
    for (i = 0; i < numSprays; i++) {
      PartSys->sources[i].source.x = (PartSys->maxX + 1) >> 1; // center
      PartSys->sources[i].source.y = (PartSys->maxY + 1) >> 1; // center
      PartSys->sources[i].source.hue = i * 16; // even color distribution
      PartSys->sources[i].maxLife = 400;
      PartSys->sources[i].minLife = 200;
    }
    PartSys->setKillOutOfBounds(true);
  }
  else
    PartSys = reinterpret_cast<ParticleSystem2D *>(SEGENV.data); // if not first call, just set the pointer to the PS

  if (PartSys == nullptr)
    FX_FALLBACK_STATIC; // something went wrong, no data!

  PartSys->updateSystem(); // update system properties (dimensions and data pointers)
  numSprays = min(PartSys->numSources, (uint32_t)NUMBEROFSOURCES);

  um_data_t *um_data = getAudioData();
  uint8_t *fftResult = (uint8_t *)um_data->u_data[2]; // 16 bins with FFT data, log mapped already, each band contains frequency amplitude 0-255
  uint32_t threshold = 300 - SEGMENT.intensity;

  if (SEGMENT.check2)
    SEGENV.aux0 += SEGMENT.custom1 << 2;
  else
    SEGENV.aux0 -= SEGMENT.custom1 << 2;

  uint16_t angleoffset = (uint16_t)0xFFFF / (uint16_t)numSprays;
  uint32_t j = hw_random16(numSprays); // start with random spray so all get a chance to emit a particle if maximum number of particles alive is reached.
  for (i = 0; i < numSprays; i++) {
    if (SEGMENT.call % (32 - (SEGMENT.custom2 >> 3)) == 0 && SEGMENT.custom2 > 0)
      PartSys->sources[j].source.hue += 1 + (SEGMENT.custom2 >> 4);

    PartSys->sources[j].var = SEGMENT.custom3 >> 2;
    int8_t emitspeed = 5 + (((uint32_t)fftResult[j] * ((uint32_t)SEGMENT.speed + 20)) >> 10); // emit speed according to loudness of band
    uint16_t emitangle = j * angleoffset + SEGENV.aux0;

    uint32_t emitparticles = 0;
    if (fftResult[j] > threshold)
      emitparticles = 1;
    else if (fftResult[j] > 0) { // band has low value
      uint32_t restvolume = ((threshold - fftResult[j]) >> 2) + 2;
      if (hw_random16() % restvolume == 0)
        emitparticles = 1;
    }
    if (emitparticles)
      PartSys->angleEmit(PartSys->sources[j], emitangle, emitspeed);

    j = (j + 1) % numSprays;
  }
  PartSys->update(); // update and render
}
static const char _data_FX_MODE_PARTICLECIRCULARGEQ[] PROGMEM = "PS GEQ Nova@Speed,Intensity,Rotation Speed,Color Change,Nozzle,,Direction;;!;2f;pal=13,ix=180,c1=0,c2=0,c3=8";

/*
  Particle replacement of Ghost Rider by DedeHai (Damian Schneider), original FX by stepko adapted by Blaz Kristan (AKA blazoncek)
*/
#define MAXANGLESTEP 2200 //32767 means 180°
void mode_particleghostrider(void) {
  ParticleSystem2D *PartSys = nullptr;
  PSsettings2D ghostsettings;
  ghostsettings.asByte = 0b0000011; //enable wrapX and wrapY

  if (SEGMENT.call == 0) { // initialization
    if (!initParticleSystem2D(PartSys, 1)) // init, no additional data needed
      FX_FALLBACK_STATIC; // allocation failed or not 2D
    PartSys->setKillOutOfBounds(true); // out of bounds particles dont return (except on top, taken care of by gravity setting)
    PartSys->sources[0].maxLife = 260; // lifetime in frames
    PartSys->sources[0].minLife = 250;
    PartSys->sources[0].source.x = hw_random16(PartSys->maxX);
    PartSys->sources[0].source.y = hw_random16(PartSys->maxY);
    SEGENV.step = hw_random16(MAXANGLESTEP) - (MAXANGLESTEP>>1); // angle increment
  }
  else {
    PartSys = reinterpret_cast<ParticleSystem2D *>(SEGENV.data); // if not first call, just set the pointer to the PS
  }

  if (PartSys == nullptr)
    FX_FALLBACK_STATIC; // something went wrong, no data!

  if (SEGMENT.intensity > 0) { // spiraling
    if (SEGENV.aux1) {
      SEGENV.step += SEGMENT.intensity>>3;
      if ((int32_t)SEGENV.step > MAXANGLESTEP)
        SEGENV.aux1 = 0;
    }
    else {
      SEGENV.step -= SEGMENT.intensity>>3;
      if ((int32_t)SEGENV.step < -MAXANGLESTEP)
        SEGENV.aux1 = 1;
    }
  }
  // Particle System settings
  PartSys->updateSystem(); // update system properties (dimensions and data pointers)
  PartSys->setMotionBlur(SEGMENT.custom1);
  PartSys->sources[0].var = SEGMENT.custom3 >> 1;

  // color by age (PS 'color by age' always starts with hue = 255, don't want that here)
  if (SEGMENT.check1) {
    for (uint32_t i = 0; i < PartSys->usedParticles; i++) {
      PartSys->particles[i].hue = PartSys->sources[0].source.hue + (PartSys->particles[i].ttl<<2);
    }
  }

  // enable/disable walls
  ghostsettings.bounceX = SEGMENT.check2;
  ghostsettings.bounceY = SEGMENT.check2;

  SEGENV.aux0 += (int32_t)SEGENV.step; // step is angle increment
  uint16_t emitangle = SEGENV.aux0 + 32767; // +180°
  int32_t speed = map(SEGMENT.speed, 0, 255, 12, 64);
  PartSys->sources[0].source.vx = ((int32_t)cos16_t(SEGENV.aux0) * speed) / (int32_t)32767;
  PartSys->sources[0].source.vy = ((int32_t)sin16_t(SEGENV.aux0) * speed) / (int32_t)32767;
  PartSys->sources[0].source.ttl = 500; // source never dies (note: setting 'perpetual' is not needed if replenished each frame)
  PartSys->particleMoveUpdate(PartSys->sources[0].source, PartSys->sources[0].sourceFlags, &ghostsettings);
  // set head (steal one of the particles)
  PartSys->particles[PartSys->usedParticles-1].x = PartSys->sources[0].source.x;
  PartSys->particles[PartSys->usedParticles-1].y = PartSys->sources[0].source.y;
  PartSys->particles[PartSys->usedParticles-1].ttl = 255;
  PartSys->particles[PartSys->usedParticles-1].sat = 0; //white
  // emit two particles
  PartSys->angleEmit(PartSys->sources[0], emitangle, speed);
  PartSys->angleEmit(PartSys->sources[0], emitangle, speed);
  if (SEGMENT.call % (11 - (SEGMENT.custom2 / 25)) == 0) { // every nth frame, cycle color and emit particles
    PartSys->sources[0].source.hue++;
  }
  if (SEGMENT.custom2 > 190) //fast color change
    PartSys->sources[0].source.hue += (SEGMENT.custom2 - 190) >> 2;

  PartSys->update(); // update and render
}
static const char _data_FX_MODE_PARTICLEGHOSTRIDER[] PROGMEM = "PS Ghost Rider@Speed,Spiral,Blur,Color Cycle,Spread,AgeColor,Walls;;!;2;pal=1,sx=70,ix=0,c1=220,c2=30,c3=21,o1=1";

/*
  PS Blobs: large particles bouncing around, changing size and form
  Uses palette for particle color
  by DedeHai (Damian Schneider)
*/
void mode_particleblobs(void) {
  ParticleSystem2D *PartSys = nullptr;

  if (SEGMENT.call == 0) {
    if (!initParticleSystem2D(PartSys, 0, 0, true, true)) //init, no additional bytes, advanced size & size control
      FX_FALLBACK_STATIC; // allocation failed or not 2D
    PartSys->setBounceX(true);
    PartSys->setBounceY(true);
    PartSys->setWallHardness(255);
    PartSys->setWallRoughness(255);
    PartSys->setCollisionHardness(255);
    PartSys->perParticleSize = true; // enable per particle size control
  }
  else
    PartSys = reinterpret_cast<ParticleSystem2D *>(SEGENV.data); // if not first call, just set the pointer to the PS

  if (PartSys == nullptr)
    FX_FALLBACK_STATIC; // something went wrong, no data!

  PartSys->updateSystem(); // update system properties (dimensions and data pointers)
  PartSys->setUsedParticles(map(SEGMENT.intensity, 0, 255, 25, 128)); // minimum 10%, maximum 50% of available particles (note: PS ensures at least 1)
  PartSys->enableParticleCollisions(SEGMENT.check2);

  for (uint32_t i = 0; i < PartSys->usedParticles; i++) { // update particles
    if (SEGENV.aux0 != SEGMENT.speed || PartSys->particles[i].ttl == 0) { // speed changed or dead
      PartSys->particles[i].vx = (int8_t)hw_random16(SEGMENT.speed >> 1) - (SEGMENT.speed >> 2); // +/- speed/4
      PartSys->particles[i].vy = (int8_t)hw_random16(SEGMENT.speed >> 1) - (SEGMENT.speed >> 2);
    }
    if (SEGENV.aux1 != SEGMENT.custom1 || PartSys->particles[i].ttl == 0) // size changed or dead
      PartSys->advPartSize[i].maxsize = 60 + (SEGMENT.custom1 >> 1) + hw_random16((SEGMENT.custom1 >> 2)); // set each particle to slightly randomized size

    //PartSys->particles[i].perpetual = SEGMENT.check2; //infinite life if set
    if (PartSys->particles[i].ttl == 0) { // find dead particle, renitialize
      PartSys->particles[i].ttl = 300 + hw_random16(((uint16_t)SEGMENT.custom2 << 3) + 100);
      PartSys->particles[i].x = hw_random(PartSys->maxX);
      PartSys->particles[i].y = hw_random16(PartSys->maxY);
      PartSys->particles[i].hue = hw_random16(); // set random color
      PartSys->particleFlags[i].collide = true; // enable collision for particle
      PartSys->advPartProps[i].size = 0; // start out small
      PartSys->advPartSize[i].asymmetry = hw_random16(220);
      PartSys->advPartSize[i].asymdir = hw_random16(255);
      // set advanced size control properties
      PartSys->advPartSize[i].grow = true;
      PartSys->advPartSize[i].growspeed = 1 + hw_random16(9);
      PartSys->advPartSize[i].shrinkspeed = 1 + hw_random16(9);
      PartSys->advPartSize[i].wobblespeed = 1 + hw_random16(3);
    }
    //PartSys->advPartSize[i].asymmetry++;
    PartSys->advPartSize[i].pulsate = SEGMENT.check3;
    PartSys->advPartSize[i].wobble = SEGMENT.check1;
  }
  SEGENV.aux0 = SEGMENT.speed; //write state back
  SEGENV.aux1 = SEGMENT.custom1;

  um_data_t *um_data;
  if (UsermodManager::getUMData(&um_data, USERMOD_ID_AUDIOREACTIVE)) { // get AR data if available, do not use simulated data
    uint8_t volumeSmth = (uint8_t)(*(float*)um_data->u_data[0]);
    for (uint32_t i = 0; i < PartSys->usedParticles; i++) { // update particles
      if (SEGMENT.check3) //pulsate selected
        PartSys->advPartProps[i].size = volumeSmth;
    }
  }

  PartSys->setMotionBlur(((SEGMENT.custom3) << 3) + 7);
  PartSys->update(); // update and render
}
static const char _data_FX_MODE_PARTICLEBLOBS[] PROGMEM = "PS Blobs@Speed,Blobs,Size,Life,Blur,Wobble,Collide,Pulsate;;!;2v;sx=30,ix=64,c1=200,c2=130,c3=0,o3=1";

/*
  Particle Galaxy, particles spiral like in a galaxy
  Uses palette for particle color
  by DedeHai (Damian Schneider)
*/
void mode_particlegalaxy(void) {
  ParticleSystem2D *PartSys = nullptr;
  PSsettings2D sourcesettings;
  sourcesettings.asByte = 0b00001100; // PS settings for bounceY, bounceY used for source movement (it always bounces whereas particles do not)
  if (SEGMENT.call == 0) { // initialization
    if (!initParticleSystem2D(PartSys, 1, 0, true)) // init using 1 source and advanced particle settings
      FX_FALLBACK_STATIC; // allocation failed or not 2D
    PartSys->sources[0].source.vx = -4; // will collide with wall and get random bounce direction
    PartSys->sources[0].source.x =  PartSys->maxX >> 1; // start in the center
    PartSys->sources[0].source.y =  PartSys->maxY >> 1;
    PartSys->sources[0].sourceFlags.perpetual = true; //source does not age
    PartSys->sources[0].maxLife = 4000; // lifetime in frames
    PartSys->sources[0].minLife = 800;
    PartSys->sources[0].source.hue = hw_random16(); // start with random color
    PartSys->setWallHardness(255);  //bounce forever
    PartSys->setWallRoughness(200); //randomize wall bounce
  }
  else {
    PartSys = reinterpret_cast<ParticleSystem2D *>(SEGENV.data); // if not first call, just set the pointer to the PS
  }
  if (PartSys == nullptr)
    FX_FALLBACK_STATIC; // something went wrong, no data!
  // Particle System settings
  PartSys->updateSystem(); // update system properties (dimensions and data pointers)
  uint8_t particlesize = SEGMENT.custom1;
  PartSys->setParticleSize(particlesize); // set size globally
  PartSys->setMotionBlur(250 * SEGMENT.check3); // adds trails to single/quad pixel particles, no effect if size > 1

  if ((SEGMENT.call % ((33 - SEGMENT.custom3) >> 1)) == 0) // change hue of emitted particles
    PartSys->sources[0].source.hue+=2;

  if (hw_random8() < (10 + (SEGMENT.intensity >> 1))) // 5%-55% chance to emit a particle in this frame
    PartSys->sprayEmit(PartSys->sources[0]);

  if ((SEGMENT.call & 0x3) == 0) // every 4th frame, move the emitter
    PartSys->particleMoveUpdate(PartSys->sources[0].source, PartSys->sources[0].sourceFlags, &sourcesettings);

  // move alive particles in a spiral motion (or almost straight in fast starfield mode)
  int32_t centerx = PartSys->maxX >> 1; // center of matrix in subpixel coordinates
  int32_t centery = PartSys->maxY >> 1;
  if (SEGMENT.check2) { // starfield mode
    PartSys->setKillOutOfBounds(true);
    PartSys->sources[0].var = 7; // emiting variation
    PartSys->sources[0].source.x =  centerx; // set emitter to center
    PartSys->sources[0].source.y =  centery;
  }
  else {
    PartSys->setKillOutOfBounds(false);
    PartSys->sources[0].var = 1; // emiting variation
  }
  for (uint32_t i = 0; i < PartSys->usedParticles; i++) { //check all particles
    if (PartSys->particles[i].ttl == 0) continue; //skip dead particles
    // (dx/dy): vector pointing from particle to center
    int32_t dx = centerx - PartSys->particles[i].x;
    int32_t dy = centery - PartSys->particles[i].y;
    //speed towards center:
    int32_t distance = sqrt32_bw(dx * dx + dy * dy); // absolute distance to center
    if (distance < 20) distance = 20; // avoid division by zero, keep a minimum
    int32_t speedfactor;
    if (SEGMENT.check2) { // starfield mode
      speedfactor = 1 + (1 + (SEGMENT.speed >> 1)) * distance; // speed increases towards edge
      //apply velocity
      PartSys->particles[i].x += (-speedfactor * dx) / 400000 - (dy >> 6);
      PartSys->particles[i].y += (-speedfactor * dy) / 400000 + (dx >> 6);
    }
    else {
      speedfactor = 2 + (((50 + SEGMENT.speed) << 6) / distance); // speed increases towards center
      // rotate clockwise
      int32_t tempVx = (-speedfactor * dy); // speed is orthogonal to center vector
      int32_t tempVy =  (speedfactor * dx);
      //add speed towards center to make particles spiral in
      int vxc = (dx << 9) / (distance - 19); // subtract value from distance to make the pull-in force a bit stronger (helps on faster speeds)
      int vyc = (dy << 9) / (distance - 19);
      //apply velocity
      PartSys->particles[i].x += (tempVx + vxc) / 1024; // note: cannot use bit shift as that causes asymmetric rounding
      PartSys->particles[i].y += (tempVy + vyc) / 1024;

      if (distance < 128) { // close to center
        if (PartSys->particles[i].ttl > 3)
          PartSys->particles[i].ttl -= 4; //age fast
        PartSys->particles[i].sat = distance << 1; // turn white towards center
      }
    }
    if(SEGMENT.custom3 == 31) // color by age but mapped to 1024 as particles have a long life, since age is random, this gives more or less random colors
      PartSys->particles[i].hue = PartSys->particles[i].ttl >> 2;
    else if(SEGMENT.custom3 == 0) // color by distance
      PartSys->particles[i].hue = map(distance, 20, (PartSys->maxX + PartSys->maxY) >> 2, 0, 180); // color by distance to center
  }

  PartSys->update(); // update and render
}
static const char _data_FX_MODE_PARTICLEGALAXY[] PROGMEM = "PS Galaxy@!,!,Size,,Color,,Starfield,Trace;;!;2;pal=59,sx=80,c1=1,c3=4";

#endif //WLED_DISABLE_PARTICLESYSTEM2D
#endif // WLED_DISABLE_2D

///////////////////////////
// 1D Particle System FX //
///////////////////////////

#ifndef WLED_DISABLE_PARTICLESYSTEM1D
/*
  Particle version of Drip and Rain
  Uses palette for particle color
  by DedeHai (Damian Schneider)
*/
void mode_particleDrip(void) {
  ParticleSystem1D *PartSys = nullptr;
  //uint8_t numSprays;
  if (SEGMENT.call == 0) { // initialization
    if (!initParticleSystem1D(PartSys, 4)) // init
      FX_FALLBACK_STATIC; // allocation failed or single pixel
    PartSys->setKillOutOfBounds(true); // out of bounds particles dont return (except on top, taken care of by gravity setting)
    PartSys->sources[0].source.hue = hw_random16();
    SEGENV.aux1 = 0xFFFF; // invalidate
  }
  else
    PartSys = reinterpret_cast<ParticleSystem1D *>(SEGENV.data); // if not first call, just set the pointer to the PS

  if (PartSys == nullptr)
    FX_FALLBACK_STATIC; // something went wrong, no data!

  // Particle System settings
  PartSys->updateSystem(); // update system properties (dimensions and data pointers)
  PartSys->setBounce(true);
  PartSys->setWallHardness(50);

  PartSys->setMotionBlur(SEGMENT.custom2); // anable motion blur
  PartSys->setGravity(SEGMENT.custom3 >> 1); // set gravity (8 is default strength)
  PartSys->setParticleSize(SEGMENT.check3); // 1 or 2 pixel rendering

  if (SEGMENT.check2) { //collisions enabled
    PartSys->enableParticleCollisions(true); //enable, full hardness
  }
  else
    PartSys->enableParticleCollisions(false);

  PartSys->sources[0].sourceFlags.collide = false; //drops do not collide

  if (SEGMENT.check1) { //rain mode, emit at random position, short life (3-8 seconds at 50fps)
    if (SEGMENT.custom1 == 0) //splash disabled, do not bounce raindrops
      PartSys->setBounce(false);
    PartSys->sources[0].var = 5;
    PartSys->sources[0].v = -(8 + (SEGMENT.speed >> 2)); //speed + var must be < 128, inverted speed (=down)
    // lifetime in frames
    PartSys->sources[0].minLife = 30;
    PartSys->sources[0].maxLife = 200;
    PartSys->sources[0].source.x = hw_random(PartSys->maxX); //random emit position
  }
  else { //drip
    PartSys->sources[0].var = 0;
    PartSys->sources[0].v = -(SEGMENT.speed >> 1); //speed + var must be < 128, inverted speed (=down)
    PartSys->sources[0].minLife = 3000;
    PartSys->sources[0].maxLife = 3000;
    PartSys->sources[0].source.x = PartSys->maxX - PS_P_RADIUS_1D;
  }

  if (SEGENV.aux1 != SEGMENT.intensity) //slider changed
    SEGENV.aux0 = 1; //must not be zero or "% 0" happens below which crashes on ESP32

  SEGENV.aux1 = SEGMENT.intensity; // save state

  // every nth frame emit a particle
  if (SEGMENT.call % SEGENV.aux0 == 0) {
    int32_t interval = 300 / ((SEGMENT.intensity) + 1);
    SEGENV.aux0 = interval + hw_random(interval + 5);
    // if (SEGMENT.check1) // rain mode
    //   PartSys->sources[0].source.hue = 0;
    // else
    PartSys->sources[0].source.hue = hw_random8(); //set random color  TODO: maybe also not random but color cycling? need another slider or checkmark for this.
    PartSys->sprayEmit(PartSys->sources[0]);
  }

  for (uint32_t i = 0; i < PartSys->usedParticles; i++) { // check all particles
    if (PartSys->particles[i].ttl) {
      if (PartSys->particleFlags[i].collide == false) { // use collision flag to identify splash particles
        if (PartSys->particles[i].x < (PS_P_RADIUS_1D << 1)) { // reached bottom
          if (PartSys->particles[i].ttl > 120) // short life: make drop particle fade out and die
            PartSys->particles[i].ttl = 120;
          if (SEGMENT.custom1 > 0) { // splash enabled
            PartSys->particles[i].ttl = 0; // kill drop particle, replace with splash
            PartSys->sources[0].maxLife = 160;
            PartSys->sources[0].minLife = 40;
            PartSys->sources[0].var = 10 + (SEGMENT.custom1 >> 3);
            PartSys->sources[0].v = 0;
            PartSys->sources[0].source.hue = PartSys->particles[i].hue;
            PartSys->sources[0].source.x = PS_P_RADIUS_1D;
            PartSys->sources[0].sourceFlags.collide = true; //splashes do collide if enabled
            for (int j = 0; j < 2 + (SEGMENT.custom1 >> 2); j++) {
              PartSys->sprayEmit(PartSys->sources[0]);
            }
          }
        }
      } else {
        PartSys->particles[i].ttl--; // age splash particles faster (allows for higher splash brightness)
      }
    }

    if (SEGMENT.check1) { //rain mode, fade hue to max
      if (PartSys->particles[i].hue < 245)
        PartSys->particles[i].hue += 8;
    }
    //increase speed on high settings by calling the move function twice note: this can lead to missed collisions
    if (SEGMENT.speed > 200)
      PartSys->particleMoveUpdate(PartSys->particles[i], PartSys->particleFlags[i]);
  }

  PartSys->update(); // update and render
}
static const char _data_FX_MODE_PARTICLEDRIP[] PROGMEM = "PS DripDrop@Speed,!,Splash,Blur,Gravity,Rain,PushSplash,Smooth;,!;!;1;pal=0,sx=150,ix=25,c1=220,c2=30,c3=21";


/*
  Particle Version of "Bouncing Balls by Aircoookie"
  Also does rolling balls and juggle (and popcorn)
  Uses palette for particle color
  by DedeHai (Damian Schneider)
*/
void mode_particlePinball(void) {
  ParticleSystem1D *PartSys = nullptr;

  if (SEGMENT.call == 0) { // initialization
    if (!initParticleSystem1D(PartSys, 1, 128, 0, true)) // init
      FX_FALLBACK_STATIC; // allocation failed or is single pixel
    PartSys->sources[0].sourceFlags.collide = true; // seeded particles will collide (if enabled)
    PartSys->sources[0].source.x = -1000; // shoot up from below
    //PartSys->setKillOutOfBounds(true); // out of bounds particles dont return (except on top, taken care of by gravity setting)
    SEGENV.aux0 = 1;
    SEGENV.aux1 = 5000; // set settings out of range to ensure uptate on first call
  }
  else
    PartSys = reinterpret_cast<ParticleSystem1D *>(SEGENV.data); // if not first call, just set the pointer to the PS

  if (PartSys == nullptr)
    FX_FALLBACK_STATIC; // something went wrong, no data!

  // Particle System settings
  //uint32_t hardness = 240 + (SEGMENT.custom1>>4);
  PartSys->updateSystem(); // update system properties (dimensions and data pointers)
  PartSys->setGravity(map(SEGMENT.custom3, 0 , 31, 0 , 8)); // set gravity (8 is default strength)
  PartSys->setBounce(SEGMENT.custom3); // disables bounce if no gravity is used
  PartSys->setMotionBlur(SEGMENT.custom2); // anable motion blur
  PartSys->enableParticleCollisions(SEGMENT.check1, 255); // enable collisions and set particle collision to high hardness
  PartSys->setColorByPosition(SEGMENT.check3);
  uint32_t maxParticles = max(20, SEGMENT.intensity / (1 + (SEGMENT.check2 * (SEGMENT.custom1 >> 5)))); // max particles depends on intensity and rolling balls mode + size
  if (SEGMENT.custom1 < 255)
    PartSys->setParticleSize(SEGMENT.custom1); // set size globally
  else {
    PartSys->perParticleSize = true; // use random individual particle size (see below)
    maxParticles *= 2; // use more particles if individual s  ize is used as there is more space
  }
  PartSys->setUsedParticles(maxParticles); // reduce if using larger size and rolling balls mode

  bool updateballs = false;
  if (SEGENV.aux1 != SEGMENT.speed + SEGMENT.intensity + SEGMENT.check2 + SEGMENT.custom1 + PartSys->usedParticles) { // user settings change or more particles are available
    SEGENV.step = SEGMENT.call; // reset delay
    updateballs = true;
    PartSys->sources[0].maxLife = SEGMENT.custom3 ? 1000 : 0xFFFF; // maximum lifetime in frames/2 (very long if not using gravity, this is enough to travel 4000 pixels at min speed)
    PartSys->sources[0].minLife = PartSys->sources[0].maxLife >> 1;
  }

  if (SEGMENT.check2) { // rolling balls
    PartSys->setGravity(0);
    PartSys->setWallHardness(255);
    int speedsum = 0;
    for (uint32_t i = 0; i < PartSys->usedParticles; i++) {
        PartSys->particles[i].ttl = 500; // keep particles alive
      if (updateballs) { // speed changed or particle is dead, set particle properties
        PartSys->particleFlags[i].collide = true;
        if (PartSys->particles[i].x == 0) { // still at initial position
          PartSys->particles[i].x = hw_random16(PartSys->maxX); // random initial position for all particles
          PartSys->particles[i].vx = (hw_random16() & 0x01) ? 1 : -1; // random initial direction
        }
        PartSys->particles[i].hue = hw_random8(); //set ball colors to random
        PartSys->advPartProps[i].sat = 255;
        PartSys->advPartProps[i].size = hw_random8(); // set ball size for individual size mode
      }
      speedsum += abs(PartSys->particles[i].vx);
    }
    int32_t avgSpeed = speedsum / PartSys->usedParticles;
    int32_t setSpeed = 2 + (SEGMENT.speed >> 2);
    if (avgSpeed < setSpeed) { // if balls are slow, speed up some of them at random to keep the animation going
      for (int i = 0; i < setSpeed - avgSpeed; i++) {
        int idx = hw_random16(PartSys->usedParticles);
        if (abs(PartSys->particles[idx].vx) < PS_P_MAXSPEED)
          PartSys->particles[idx].vx += PartSys->particles[idx].vx >= 0 ? 1 : -1; // add 1, keep direction
      }
    }
    else if (avgSpeed > setSpeed + 8) // if avg speed is too high, apply friction to slow them down
      PartSys->applyFriction(1);
  }
  else { // bouncing balls
    PartSys->setWallHardness(220);
    PartSys->sources[0].var = SEGMENT.speed >> 3;
    int32_t newspeed = 2 + (SEGMENT.speed >> 1) - (SEGMENT.speed >> 3);
    PartSys->sources[0].v = newspeed;
    //check for balls that are 'laying on the ground' and remove them
    for (uint32_t i = 0; i < PartSys->usedParticles; i++) {
      if (PartSys->particles[i].ttl < 50) PartSys->particles[i].ttl = 0; // no dark particles
      else if (PartSys->particles[i].vx == 0 && PartSys->particles[i].x < (PS_P_RADIUS_1D + SEGMENT.custom1))
        PartSys->particles[i].ttl -= 50; // age fast

      if (updateballs) {
        if (SEGMENT.custom3 == 0) // gravity off, update speed
          PartSys->particles[i].vx = PartSys->particles[i].vx > 0 ? newspeed : -newspeed; //keep the direction
      }
    }

    // every nth frame emit a ball
    if (SEGMENT.call > SEGENV.step) {
      int interval = 260 - ((int)SEGMENT.intensity);
      SEGENV.step += interval + hw_random16(interval);
      PartSys->sources[0].source.hue = hw_random16(); //set ball color
      PartSys->sources[0].sat = 255;
      PartSys->sources[0].size = hw_random8(); //set ball size
      PartSys->sprayEmit(PartSys->sources[0]);
    }
  }
  SEGENV.aux1 = SEGMENT.speed + SEGMENT.intensity + SEGMENT.check2 + SEGMENT.custom1 + PartSys->usedParticles;
  //for (uint32_t i = 0; i < PartSys->usedParticles; i++) {
  //  PartSys->particleMoveUpdate(PartSys->particles[i], PartSys->particleFlags[i]); // double the speed  note: this leads to bad collisions, also need to run collision detection before
  //}

  PartSys->update(); // update and render
}
static const char _data_FX_MODE_PSPINBALL[] PROGMEM = "PS Pinball@Speed,!,Size,Blur,Gravity,Collide,Rolling,Position Color;,!;!;1;pal=0,ix=220,c2=0,c3=8,o1=1";

/*
  Particle Replacement for original Dancing Shadows:
  "Spotlights moving back and forth that cast dancing shadows.
  Shine this through tree branches/leaves or other close-up objects that cast
  interesting shadows onto a ceiling or tarp.
  By Steve Pomeroy @xxv"
  Uses palette for particle color
  by DedeHai (Damian Schneider)
*/
void mode_particleDancingShadows(void) {
  ParticleSystem1D *PartSys = nullptr;

  if (SEGMENT.call == 0) { // initialization
    if (!initParticleSystem1D(PartSys, 1)) // init, one source
      FX_FALLBACK_STATIC; // allocation failed or is single pixel
    PartSys->sources[0].maxLife = 1000; //set long life (kill out of bounds is done in custom way)
    PartSys->sources[0].minLife = PartSys->sources[0].maxLife;
  }
  else {
    PartSys = reinterpret_cast<ParticleSystem1D *>(SEGENV.data); // if not first call, just set the pointer to the PS
  }

  if (PartSys == nullptr)
    FX_FALLBACK_STATIC; // something went wrong, no data!

  // Particle System settings
  PartSys->updateSystem(); // update system properties (dimensions and data pointers)
  PartSys->setMotionBlur(SEGMENT.custom1);
  if (SEGMENT.check1)
    PartSys->setSmearBlur(120); // enable smear blur
  else
    PartSys->setSmearBlur(0); // disable smear blur
  PartSys->setParticleSize(SEGMENT.check3); // 1 or 2 pixel rendering
  PartSys->setColorByPosition(SEGMENT.check2); // color fixed by position
  PartSys->setUsedParticles(map(SEGMENT.intensity, 0, 255, 10, 255)); // set percentage of particles to use

  uint32_t deadparticles = 0;
  //kill out of bounds and moving away plus change color
  for (uint32_t i = 0; i < PartSys->usedParticles; i++) {
    if (((SEGMENT.call & 0x07) == 0) && PartSys->particleFlags[i].outofbounds) { //check if out of bounds particle move away from strip, only update every 8th frame
      if ((int32_t)PartSys->particles[i].vx * PartSys->particles[i].x > 0) PartSys->particles[i].ttl = 0; //particle is moving away, kill it
    }
    PartSys->particleFlags[i].perpetual = true; //particles do not age
    if (SEGMENT.call % (32 / (1 + (SEGMENT.custom2 >> 3))) == 0)
       PartSys->particles[i].hue += 2 + (SEGMENT.custom2 >> 5);
    //note: updating speed on the fly is not accurately possible, since it is unknown which particles are assigned to which spot
    if (SEGENV.aux0 != SEGMENT.speed) { //speed changed
      //update all particle speed by setting them to current value
       PartSys->particles[i].vx = PartSys->particles[i].vx > 0 ? SEGMENT.speed >> 3 : -SEGMENT.speed >> 3;
    }
    if (PartSys->particles[i].ttl == 0) deadparticles++; // count dead particles
  }
  SEGENV.aux0 = SEGMENT.speed;

  //generate a spotlight: generates particles just outside of view
  if (deadparticles > 5 && (SEGMENT.call & 0x03) == 0) {
    //random color, random type
    uint32_t type = hw_random16(SPOT_TYPES_COUNT);
    int8_t speed = 2 + hw_random16(2 + (SEGMENT.speed >> 1)) + (SEGMENT.speed >> 4);
    int32_t width = hw_random16(1, 10);
    uint32_t ttl = 300; //ttl is particle brightness (below perpetual is set so it does not age, i.e. ttl stays at this value)
    int32_t position;
    //choose random start position, left and right from the segment
    if (hw_random() & 0x01) {
      position = PartSys->maxXpixel;
      speed = -speed;
    }
    else
      position = -width;

    PartSys->sources[0].v = speed; //emitted particle speed
    PartSys->sources[0].source.hue = hw_random8(); //random spotlight color
    for (int32_t i = 0; i < width; i++) {
      if (width > 1) {
        switch (type) {
          case SPOT_TYPE_SOLID:
            //nothing to do
            break;

          case SPOT_TYPE_GRADIENT:
            ttl = cubicwave8(map(i, 0, width - 1, 0, 255));
            ttl = ttl*ttl >> 8; //make gradient more pronounced
            break;

          case SPOT_TYPE_2X_GRADIENT:
            ttl = cubicwave8(2 * map(i, 0, width - 1, 0, 255));
            ttl = ttl*ttl >> 8;
            break;

          case SPOT_TYPE_2X_DOT:
            if (i > 0) position++; //skip one pixel
            i++;
            break;

          case SPOT_TYPE_3X_DOT:
            if (i > 0) position += 2; //skip two pixels
            i+=2;
            break;

          case SPOT_TYPE_4X_DOT:
            if (i > 0) position += 3; //skip three pixels
            i+=3;
            break;
        }
      }
      //emit particle
      //set the particle source position:
      PartSys->sources[0].source.x = position * PS_P_RADIUS_1D;
      uint32_t partidx = PartSys->sprayEmit(PartSys->sources[0]);
      PartSys->particles[partidx].ttl = ttl;
      position++; //do the next pixel
    }
  }

  PartSys->update(); // update and render
}
static const char _data_FX_MODE_PARTICLEDANCINGSHADOWS[] PROGMEM = "PS Dancing Shadows@Speed,!,Blur,Color Cycle,,Smear,Position Color,Smooth;,!;!;1;sx=100,ix=180,c1=0,c2=0";

/*
  Particle Fireworks 1D replacement
  Uses palette for particle color
  by DedeHai (Damian Schneider)
*/
void mode_particleFireworks1D(void) {
  ParticleSystem1D *PartSys = nullptr;
  uint8_t *forcecounter;

  if (SEGMENT.call == 0) { // initialization
    if (!initParticleSystem1D(PartSys, 4, 150, 4, true)) // init advanced particle system
      FX_FALLBACK_STATIC; // allocation failed or is single pixel
    PartSys->setKillOutOfBounds(true);
    PartSys->sources[0].sourceFlags.custom1 = 1; // set rocket state to standby
  }
  else
    PartSys = reinterpret_cast<ParticleSystem1D *>(SEGENV.data); // if not first call, just set the pointer to the PS
  if (PartSys == nullptr)
    FX_FALLBACK_STATIC; // something went wrong, no data!

  // Particle System settings
  PartSys->updateSystem(); // update system properties (dimensions and data pointers)
  forcecounter = PartSys->PSdataEnd;
  PartSys->setMotionBlur(SEGMENT.custom2); // anable motion blur
  int32_t gravity = (1 + (SEGMENT.speed >> 3)); // gravity value used for rocket speed calculation
  PartSys->setGravity(SEGMENT.speed ? gravity : 0); // set gravity
  PartSys->setParticleSize(SEGMENT.check3); // 1 or 2 pixel rendering (global size, disables per particle size)

  if (PartSys->sources[0].sourceFlags.custom1 == 1) { // rocket is on standby
    PartSys->sources[0].source.ttl--;
    if (PartSys->sources[0].source.ttl == 0) { // time is up, relaunch

      if (hw_random8() < SEGMENT.custom1) // randomly choose direction according to slider, fire at start of segment if true
        SEGENV.aux0 = 1;
      else
        SEGENV.aux0 = 0;

      PartSys->sources[0].sourceFlags.custom1 = 0; //flag used for rocket state
      PartSys->sources[0].source.hue = hw_random16(); // different color for each launch
      PartSys->sources[0].var = 10 * SEGMENT.check2; // emit variation, 0 if trail mode is off
      PartSys->sources[0].v = -10 * SEGMENT.check2; // emit speed, 0 if trail mode is off
      PartSys->sources[0].minLife = 180;
      PartSys->sources[0].maxLife = SEGMENT.check2 ? 700 : 240; // exhaust particle life
      PartSys->sources[0].source.x = SEGENV.aux0 * PartSys->maxX; // start from bottom or top
      uint32_t speed = sqrt((gravity * ((PartSys->maxX >> 2) + hw_random16(PartSys->maxX >> 1))) >> 4); // set speed such that rocket explods in frame
      PartSys->sources[0].source.vx = min(speed, (uint32_t)127);
      PartSys->sources[0].source.ttl = 4000;
      PartSys->sources[0].sat = 30; // low saturation exhaust
      PartSys->sources[0].sourceFlags.reversegrav = false ; // normal gravity

      if (SEGENV.aux0) { // inverted rockets launch from end
        PartSys->sources[0].sourceFlags.reversegrav = true;
        //PartSys->sources[0].source.x = PartSys->maxX; // start from top
        PartSys->sources[0].source.vx = -PartSys->sources[0].source.vx; // revert direction
        PartSys->sources[0].v = -PartSys->sources[0].v; // invert exhaust emit speed
      }
    }
  }
  else { // rocket is launched
    int32_t rocketgravity = -gravity;
    int32_t currentspeed = PartSys->sources[0].source.vx;
    if (SEGENV.aux0) { // negative speed rocket
      rocketgravity = -rocketgravity;
      currentspeed = -currentspeed;
    }
    PartSys->applyForce(PartSys->sources[0].source, rocketgravity, forcecounter[0]);
    PartSys->particleMoveUpdate(PartSys->sources[0].source, PartSys->sources[0].sourceFlags);
    PartSys->particleMoveUpdate(PartSys->sources[0].source, PartSys->sources[0].sourceFlags); // increase rocket speed by calling the move function twice, also ages twice
    uint32_t rocketheight = SEGENV.aux0 ? PartSys->maxX - PartSys->sources[0].source.x : PartSys->sources[0].source.x;

    if (currentspeed < 0 && PartSys->sources[0].source.ttl > 50) // reached apogee
      PartSys->sources[0].source.ttl = 50 - gravity;// min((uint32_t)50, 15 + (rocketheight >> (PS_P_RADIUS_SHIFT_1D + 3))); // alive for a few more frames

    if (PartSys->sources[0].source.ttl < 2) { // explode
      PartSys->sources[0].sourceFlags.custom1 = 1; // set standby state
      PartSys->sources[0].var = 5 + ((((PartSys->maxX >> 1) + rocketheight) * (20 + (SEGMENT.intensity << 1))) / (PartSys->maxX << 2)); // set explosion particle speed
      PartSys->sources[0].minLife = 1200;
      PartSys->sources[0].maxLife = 2600;
      PartSys->sources[0].source.ttl = 100 + hw_random16(64 - (SEGMENT.speed >> 2)); // standby time til next launch
      PartSys->sources[0].sat = SEGMENT.custom3 < 16 ? 10 + (SEGMENT.custom3 << 4) : 255; //color saturation
      PartSys->sources[0].size = SEGMENT.check3 ? hw_random16(SEGMENT.intensity) : 0; // random particle size in explosion
      uint32_t explosionsize = 8 + (PartSys->maxXpixel >> 2) + (PartSys->sources[0].source.x >> (PS_P_RADIUS_SHIFT_1D - 1));
      explosionsize += hw_random16((explosionsize * SEGMENT.intensity) >> 8);
      PartSys->setColorByAge(false); // disable
      PartSys->setColorByPosition(false); // disable
      for (uint32_t e = 0; e < explosionsize; e++) { // emit explosion particles
        int idx = PartSys->sprayEmit(PartSys->sources[0]); // emit a particle
        if (idx < 0) break; // no more particles available
        if(SEGMENT.custom3 > 23) {
          if(SEGMENT.custom3 == 31) { // highest slider value
            PartSys->setColorByAge(SEGMENT.check1); // color by age if colorful mode is enabled
            PartSys->setColorByPosition(!SEGMENT.check1); // color by position otherwise
          }
          else { // if custom3 is set to high value (but not highest), set particle color by initial speed
            PartSys->particles[idx].hue = map(abs(PartSys->particles[idx].vx), 0, PartSys->sources[0].var, 0, 16 + hw_random16(200)); // set hue according to speed, use random amount of palette width
            PartSys->particles[idx].hue += PartSys->sources[0].source.hue; // add hue offset of the rocket (random starting color)
          }
        }
        else {
          if (SEGMENT.check1) // colorful mode
            PartSys->sources[0].source.hue = hw_random16(); //random color for each particle
        }
      }
    }
  }
  if ((SEGMENT.call & 0x01) == 0 && PartSys->sources[0].sourceFlags.custom1 == false) // every second frame and not in standby
    PartSys->sprayEmit(PartSys->sources[0]); // emit exhaust particle

  if ((SEGMENT.call & 0x03) == 0) // every fourth frame
    PartSys->applyFriction(1); // apply friction to all particles

  PartSys->update(); // update and render

  for (uint32_t i = 0; i < PartSys->usedParticles; i++) {
    if (PartSys->particles[i].ttl > 20) PartSys->particles[i].ttl -= 20; //ttl is linked to brightness, this allows to use higher brightness but still a short spark lifespan
    else PartSys->particles[i].ttl = 0;
  }
}
static const char _data_FX_MODE_PS_FIREWORKS1D[] PROGMEM = "PS Fireworks 1D@Gravity,Explosion,Firing side,Blur,Color,Colorful,Trail,Smooth;,!;!;1;c2=30,o1=1";

/*
  Particle based Sparkle effect
  Uses palette for particle color
  by DedeHai (Damian Schneider)
*/
void mode_particleSparkler(void) {
  ParticleSystem1D *PartSys = nullptr;
  uint32_t numSparklers;
  PSsettings1D sparklersettings;
  sparklersettings.asByte = 0; // PS settings for sparkler (set below)

  if (SEGMENT.call == 0) { // initialization
    if (!initParticleSystem1D(PartSys, 16, 128 ,0, true)) // init, no additional data needed
      FX_FALLBACK_STATIC; // allocation failed or is single pixel
  } else
    PartSys = reinterpret_cast<ParticleSystem1D *>(SEGENV.data); // if not first call, just set the pointer to the PS
  if (PartSys == nullptr)
    FX_FALLBACK_STATIC; // something went wrong, no data!

  // Particle System settings
  PartSys->updateSystem(); // update system properties (dimensions and data pointers)

  sparklersettings.wrap = !SEGMENT.check2;
  sparklersettings.bounce = SEGMENT.check2; // note: bounce always takes priority over wrap

  numSparklers = PartSys->numSources;
  PartSys->setMotionBlur(SEGMENT.custom2); // anable motion blur/overlay
  //PartSys->setSmearBlur(SEGMENT.custom2); // anable smearing blur
  PartSys->setParticleSize( SEGMENT.check3 ? 60 : 0); // single pixel or large particle rendering

  for (uint32_t i = 0; i < numSparklers; i++) {
    PartSys->sources[i].source.hue = hw_random16();
    PartSys->sources[i].var = 0; // sparks stationary
    PartSys->sources[i].minLife = 150 + SEGMENT.intensity;
    PartSys->sources[i].maxLife = 250 + (SEGMENT.intensity << 1);
    int32_t speed = SEGMENT.speed >> 1;
    if (SEGMENT.check1) // sparks move (slide option)
      PartSys->sources[i].var = SEGMENT.intensity >> 3;
    PartSys->sources[i].source.vx = PartSys->sources[i].source.vx > 0 ? speed : -speed; // update speed, do not change direction
    PartSys->sources[i].source.ttl = 400; // replenish its life (setting it perpetual uses more code)
    PartSys->sources[i].sat = SEGMENT.custom1; // color saturation
    if (SEGMENT.speed == 255) // random position at highest speed setting
      PartSys->sources[i].source.x = hw_random(PartSys->maxX);
    else
      PartSys->particleMoveUpdate(PartSys->sources[i].source, PartSys->sources[i].sourceFlags, &sparklersettings); //move sparkler
  }

  numSparklers = min(1 + (SEGMENT.custom3 >> 1), (int)numSparklers);  // set used sparklers, 1 to 16

  if (SEGENV.aux0 != SEGMENT.custom3) { //number of used sparklers changed, redistribute
    for (uint32_t i = 1; i < numSparklers; i++) {
      PartSys->sources[i].source.x = (PartSys->sources[0].source.x + (PartSys->maxX / numSparklers) * i ) % PartSys->maxX; //distribute evenly
    }
  }
  SEGENV.aux0 = SEGMENT.custom3;

  for (uint32_t i = 0; i < numSparklers; i++) {
    if (hw_random()  % (((271 - SEGMENT.intensity) >> 4)) == 0)
      PartSys->sprayEmit(PartSys->sources[i]); //emit a particle
  }

  PartSys->update(); // update and render

  for (uint32_t i = 0; i < PartSys->usedParticles; i++) {
    if (PartSys->particles[i].ttl > (64 - (SEGMENT.intensity >> 2))) PartSys->particles[i].ttl -= (64 - (SEGMENT.intensity >> 2)); //ttl is linked to brightness, this allows to use higher brightness but still a short spark lifespan
    else PartSys->particles[i].ttl = 0;
  }
}
static const char _data_FX_MODE_PS_SPARKLER[] PROGMEM = "PS Sparkler@Move,!,Saturation,Blur,Sparklers,Slide,Bounce,Large;,!;!;1;pal=0,sx=255,c1=0,c2=0,c3=6";

/*
  Particle based Hourglass, particles falling at defined intervals
  Uses palette for particle color
  by DedeHai (Damian Schneider)
*/
void mode_particleHourglass(void) {
  ParticleSystem1D *PartSys = nullptr;
  constexpr int positionOffset = PS_P_RADIUS_1D / 2;; // resting position offset
  bool* direction;
  uint32_t* settingTracker;
  if (SEGMENT.call == 0) { // initialization
    if (!initParticleSystem1D(PartSys, 0, 255, 8, false)) // init
      FX_FALLBACK_STATIC; // allocation failed or is single pixel
    PartSys->setBounce(true);
    PartSys->setWallHardness(100);
  }
  else
    PartSys = reinterpret_cast<ParticleSystem1D *>(SEGENV.data); // if not first call, just set the pointer to the PS
  if (PartSys == nullptr)
    FX_FALLBACK_STATIC; // something went wrong, no data!

  // Particle System settings
  PartSys->updateSystem(); // update system properties (dimensions and data pointers)
  settingTracker = reinterpret_cast<uint32_t *>(PartSys->PSdataEnd);  //assign data pointer
  direction = reinterpret_cast<bool *>(PartSys->PSdataEnd + 4);  //assign data pointer
  PartSys->setUsedParticles(1 + ((SEGMENT.intensity * 255) >> 8));
  PartSys->setMotionBlur(SEGMENT.custom2); // anable motion blur
  PartSys->setGravity(map(SEGMENT.custom3, 0, 31, 1, 30));
  PartSys->enableParticleCollisions(true, 64); // hardness value (found by experimentation on different settings)

  uint32_t colormode = SEGMENT.custom1 >> 5; // 0-7

  if (SEGMENT.intensity != *settingTracker) { // initialize
    *settingTracker = SEGMENT.intensity;
    for (uint32_t i = 0; i < PartSys->usedParticles; i++) {
      PartSys->particleFlags[i].reversegrav = true; // resting particles dont fall
      *direction = 0; // down
      SEGENV.aux1 = 1; // initialize below
    }
    SEGENV.aux0 = PartSys->usedParticles - 1; // initial state, start with highest number particle
  }

  // re-order particles in case heavy collisions flipped particles (highest number index particle is on the "bottom")
  for (uint32_t i = 0; i < PartSys->usedParticles - 1; i++) {
    if (PartSys->particles[i].x < PartSys->particles[i+1].x && PartSys->particleFlags[i].fixed == false && PartSys->particleFlags[i+1].fixed == false) {
      std::swap(PartSys->particles[i].x, PartSys->particles[i+1].x);
    }
  }
  // calculate target position depending on direction
  auto calcTargetPos = [&](size_t i) {
    return PartSys->particleFlags[i].reversegrav ?
          PartSys->maxX - i * PS_P_RADIUS_1D - positionOffset
        : (PartSys->usedParticles - i) * PS_P_RADIUS_1D - positionOffset;
  };

  for (uint32_t i = 0; i < PartSys->usedParticles; i++) { // check if particle reached target position after falling
    if (PartSys->particleFlags[i].fixed == false && abs(PartSys->particles[i].vx) < 5) {
      int32_t targetposition = calcTargetPos(i);
      bool belowtarget = PartSys->particleFlags[i].reversegrav ? (PartSys->particles[i].x > targetposition) : (PartSys->particles[i].x < targetposition);
      bool closeToTarget = abs(targetposition - PartSys->particles[i].x) < PS_P_RADIUS_1D;
      if (belowtarget || closeToTarget) { // overshot target or close to target and slow speed
        PartSys->particles[i].x = targetposition; // set exact position
        PartSys->particleFlags[i].fixed = true;   // pin particle
      }
    }
    if (colormode == 7)
      PartSys->setColorByPosition(true); // color fixed by position
    else {
      PartSys->setColorByPosition(false);
      uint8_t basehue = ((SEGMENT.custom1 & 0x1F) << 3); // use 5 LSBs to select color
      switch(colormode) {
        case 0: PartSys->particles[i].hue = 120; break; // fixed at 120, if flip is activated, this can make red and green (use palette 34)
        case 1: PartSys->particles[i].hue = basehue; break; // fixed selectable color
        case 2: // 2 colors inverleaved (same code as 3)
        case 3: PartSys->particles[i].hue = ((SEGMENT.custom1 & 0x1F) << 1) + (i % 3)*74; break; // 3 interleved colors
        case 4: PartSys->particles[i].hue = basehue + (i * 255) / PartSys->usedParticles;  break; // gradient palette colors
        case 5: PartSys->particles[i].hue = basehue + (i * 1024) / PartSys->usedParticles;  break; // multi gradient palette colors
        case 6: PartSys->particles[i].hue = i + (strip.now >> 3);  break; // disco! moving color gradient
        default: break; // use color by position
      }
    }
    if (SEGMENT.check1 && !PartSys->particleFlags[i].reversegrav) // flip color when fallen
      PartSys->particles[i].hue += 120;
  }

  if (SEGENV.aux1 == 1) { // last countdown call before dropping starts, reset all particles
    for (uint32_t i = 0; i < PartSys->usedParticles; i++) {
      PartSys->particleFlags[i].collide = true;
      PartSys->particleFlags[i].perpetual = true;
      PartSys->particles[i].ttl = 260;
      PartSys->particles[i].x = calcTargetPos(i);
      PartSys->particleFlags[i].fixed = true;
    }
  }

  if (SEGENV.aux1 == 0) { // countdown passed, run
    if (strip.now >= SEGENV.step) { // drop a particle
      // set next drop time
      if (SEGMENT.check3 && *direction) // fast reset
        SEGENV.step = strip.now + 100; // drop one particle every 100ms
      else // normal interval
        SEGENV.step = strip.now + max(100, SEGMENT.speed * 100); // map speed slider from 0.1s to 25.5s
      if (SEGENV.aux0 < PartSys->usedParticles) {
        PartSys->particleFlags[SEGENV.aux0].reversegrav = *direction; // let this particle fall or rise
        PartSys->particleFlags[SEGENV.aux0].fixed = false; // unpin
      }
      else { // overflow
        *direction = !(*direction); // flip direction
        SEGENV.aux1 = (SEGMENT.check2) * SEGMENT.vLength() + 100; // set restart countdown, make it short if auto start is unchecked
      }
      if (*direction == 0) // down, start dropping the highest number particle
        SEGENV.aux0--; // next particle
      else
        SEGENV.aux0++;
    }
  }
  else if (SEGMENT.check2) // auto start/reset
    SEGENV.aux1--; // countdown

  PartSys->update(); // update and render
}
static const char _data_FX_MODE_PS_HOURGLASS[] PROGMEM = "PS Hourglass@Interval,!,Color,Blur,Gravity,Colorflip,Start,Fast Reset;,!;!;1;pal=34,sx=5,ix=200,c1=140,c2=80,c3=4,o1=1,o2=1,o3=1";

/*
  Particle based Spray effect (like a volcano, possible replacement for popcorn)
  Uses palette for particle color
  by DedeHai (Damian Schneider)
*/
void mode_particle1Dspray(void) {
  ParticleSystem1D *PartSys = nullptr;

  if (SEGMENT.call == 0) { // initialization
    if (!initParticleSystem1D(PartSys, 1))
      FX_FALLBACK_STATIC; // allocation failed or is single pixel
    PartSys->setKillOutOfBounds(true);
    PartSys->setWallHardness(150);
    PartSys->setParticleSize(1);
  }
  else
    PartSys = reinterpret_cast<ParticleSystem1D *>(SEGENV.data); // if not first call, just set the pointer to the PS
  if (PartSys == nullptr)
    FX_FALLBACK_STATIC; // something went wrong, no data!

  // Particle System settings
  PartSys->updateSystem(); // update system properties (dimensions and data pointers)
  PartSys->setBounce(SEGMENT.check2);
  PartSys->setMotionBlur(SEGMENT.custom2); // anable motion blur
  int32_t gravity = -((int32_t)SEGMENT.custom3 - 16);  // gravity setting, 0-15 is positive (down), 17 - 31 is negative (up)
  PartSys->setGravity(abs(gravity)); // use reversgrav setting to invert gravity (for proper 'floor' and out of bounce handling)

  PartSys->sources[0].source.hue = SEGMENT.aux0; // hw_random16();
  PartSys->sources[0].var = 20;
  PartSys->sources[0].minLife = 200;
  PartSys->sources[0].maxLife = 400;
  PartSys->sources[0].source.x = map(SEGMENT.custom1, 0 , 255, 0, PartSys->maxX); // spray position
  PartSys->sources[0].v = map(SEGMENT.speed, 0 , 255, -127 + PartSys->sources[0].var, 127 - PartSys->sources[0].var); // particle emit speed
  PartSys->sources[0].sourceFlags.reversegrav = gravity < 0 ? true : false;

  if (hw_random()  % (1 + ((255 - SEGMENT.intensity) >> 3)) == 0) {
    PartSys->sprayEmit(PartSys->sources[0]); // emit a particle
    SEGMENT.aux0++; // increment hue
  }

  //update color settings
  PartSys->setColorByAge(SEGMENT.check1); // overruled by 'color by position'
  PartSys->setColorByPosition(SEGMENT.check3);
  for (uint i = 0; i < PartSys->usedParticles; i++) {
    PartSys->particleFlags[i].reversegrav = PartSys->sources[0].sourceFlags.reversegrav; // update gravity direction
  }
  PartSys->update(); // update and render
}
static const char _data_FX_MODE_PS_1DSPRAY[] PROGMEM = "PS Spray 1D@Speed(+/-),!,Position,Blur,Gravity(+/-),AgeColor,Bounce,Position Color;,!;!;1;sx=200,ix=220,c1=0,c2=0";

/*
  Particle based balance: particles move back and forth (1D pendent to 2D particle box)
  Uses palette for particle color
  by DedeHai (Damian Schneider)
*/
void mode_particleBalance(void) {
  ParticleSystem1D *PartSys = nullptr;
  uint32_t i;

  if (SEGMENT.call == 0) { // initialization
    if (!initParticleSystem1D(PartSys, 1, 128)) // init, no additional data needed, use half of max particles
      FX_FALLBACK_STATIC; // allocation failed or is single pixel
    PartSys->setParticleSize(1);
  }
  else
    PartSys = reinterpret_cast<ParticleSystem1D *>(SEGENV.data); // if not first call, just set the pointer to the PS
  if (PartSys == nullptr)
    FX_FALLBACK_STATIC; // something went wrong, no data!

  // Particle System settings
  PartSys->updateSystem(); // update system properties (dimensions and data pointers)
  PartSys->setMotionBlur(SEGMENT.custom2); // enable motion blur
  PartSys->setBounce(!SEGMENT.check2);
  PartSys->setWrap(SEGMENT.check2);
  uint8_t hardness = SEGMENT.custom1 > 0 ? map(SEGMENT.custom1, 0, 255, 50, 250) : 200; // set hardness,  make the walls hard if collisions are disabled
  PartSys->enableParticleCollisions(SEGMENT.custom1, hardness); // enable collisions if custom1 > 0
  PartSys->setWallHardness(200);
  PartSys->setUsedParticles(map(SEGMENT.intensity, 0, 255, 10, 255));
  if (PartSys->usedParticles > SEGENV.aux1) { // more particles, reinitialize
    for (i = 0; i < PartSys->usedParticles; i++) {
      PartSys->particles[i].x = i * PS_P_RADIUS_1D;
      PartSys->particles[i].ttl = 300;
      PartSys->particleFlags[i].perpetual = true;
      PartSys->particleFlags[i].collide = true;
    }
  }
  SEGENV.aux1 = PartSys->usedParticles;

  // re-order particles in case collisions flipped particles
  for (i = 0; i < PartSys->usedParticles - 1; i++) {
    if (PartSys->particles[i].x > PartSys->particles[i+1].x) {
      if (SEGMENT.check2) { // check for wrap around
        if (PartSys->particles[i].x - PartSys->particles[i+1].x > 3 * PS_P_RADIUS_1D)
          continue;
      }
      std::swap(PartSys->particles[i].x, PartSys->particles[i+1].x);
    }
  }

  if (SEGMENT.call % (((255 - SEGMENT.speed) >> 6) + 1) == 0) { // how often the force is applied depends on speed setting
    int32_t xgravity;
    int32_t increment = (SEGMENT.speed >> 6) + 1;
    SEGENV.aux0 += increment;
    if (SEGMENT.check3) // random, use perlin noise
      xgravity = ((int16_t)perlin8(SEGENV.aux0) - 128);
    else // sinusoidal
      xgravity = (int16_t)cos8_t(SEGENV.aux0) - 128;//((int32_t)(SEGMENT.custom3 << 2) * cos8(SEGENV.aux0)
    // scale the force
    xgravity = (xgravity * ((SEGMENT.custom3+1) << 2)) / 128; // xgravity: -127 to +127
    PartSys->applyForce(xgravity);
  }

  uint32_t randomindex = hw_random16(PartSys->usedParticles);
  PartSys->particles[randomindex].vx = ((int32_t)PartSys->particles[randomindex].vx * 200) / 255;  // apply friction to random particle to reduce clumping

  //if (SEGMENT.check2 && (SEGMENT.call & 0x07) == 0) // no walls, apply friction to smooth things out
  if ((SEGMENT.call & 0x0F) == 0 && SEGMENT.custom3 > 4) // apply friction every 16th frame to smooth things out (except for low tilt)
    PartSys->applyFriction(1); // apply friction to all particles

  //update colors
  PartSys->setColorByPosition(SEGMENT.check1);
  if (!SEGMENT.check1) {
    for (i = 0; i < PartSys->usedParticles; i++) {
        PartSys->particles[i].hue = (1024 * i) / PartSys->usedParticles; // color by particle index
    }
  }
  PartSys->update(); // update and render
}
static const char _data_FX_MODE_PS_BALANCE[] PROGMEM = "PS 1D Balance@!,!,Hardness,Blur,Tilt,Position Color,Wrap,Random;,!;!;1;pal=18,c2=0,c3=4,o1=1";

/*
Particle based Chase effect
Uses palette for particle color
by DedeHai (Damian Schneider)
*/
void mode_particleChase(void) {
  ParticleSystem1D *PartSys = nullptr;
  if (SEGMENT.call == 0) { // initialization
    if (!initParticleSystem1D(PartSys, 1, 191, 2, true)) // init
      FX_FALLBACK_STATIC; // allocation failed or is single pixel
    SEGENV.aux0 = 0xFFFF; // invalidate
    *PartSys->PSdataEnd = 1; // huedir
    *(PartSys->PSdataEnd + 1) = 1; // sizedir
  }
  else
    PartSys = reinterpret_cast<ParticleSystem1D *>(SEGENV.data); // if not first call, just set the pointer to the PS
  if (PartSys == nullptr)
    FX_FALLBACK_STATIC; // something went wrong, no data!
  // Particle System settings
  PartSys->updateSystem(); // update system properties (dimensions and data pointers)
  PartSys->setColorByPosition(SEGMENT.check3);
  PartSys->setMotionBlur(7 + ((SEGMENT.custom3) << 3)); // anable motion blur
  uint32_t numParticles = 1 + map(SEGMENT.intensity, 0, 255, 0, PartSys->usedParticles / (1 + (SEGMENT.custom1 >> 5))); // depends on intensity and particle size (custom1), minimum 1
  numParticles = min(numParticles, PartSys->usedParticles); // limit to available particles
  int32_t huestep = 1 + ((((uint32_t)SEGMENT.custom2 << 19) / numParticles) >> 16); // hue increment
  uint32_t settingssum = SEGMENT.speed + SEGMENT.intensity + SEGMENT.custom1 + SEGMENT.custom2 + SEGMENT.check1 + SEGMENT.check2 + SEGMENT.check3;
  if (SEGENV.aux0 != settingssum) { // settings changed changed, update
    if (SEGMENT.check1)
      SEGENV.step = PartSys->advPartProps[0].size / 2 + (PartSys->maxX / numParticles);
    else {
      SEGENV.step = (PartSys->maxX + (PS_P_RADIUS_1D << 6)) / numParticles; // spacing between particles
      SEGENV.step = (SEGENV.step / PS_P_RADIUS_1D) * PS_P_RADIUS_1D; // round down to nearest multiple of particle subpixel unit to align to pixel grid (makes them move in union)
    }
    for (int32_t i = 0; i < (int32_t)PartSys->usedParticles; i++) {
      PartSys->advPartProps[i].sat = 255;
      PartSys->particles[i].x = (i - 1) * SEGENV.step; // distribute evenly (starts out of frame for i=0)
      PartSys->particles[i].vx =  SEGMENT.speed >> 2;
      PartSys->advPartProps[i].size = SEGMENT.custom1;
      if (SEGMENT.custom2 < 255)
        PartSys->particles[i].hue = i * huestep; // gradient distribution
      else
        PartSys->particles[i].hue = hw_random16();
    }
    SEGENV.aux0 = settingssum;
  }

  if(SEGMENT.check1) {
    huestep = 1 + (max((int)huestep, 3)  * ((int(sin16_t(strip.now * 3) + 32767))) >> 15); // changes gradient spread (scale hue step)
  }

  // wrap around (cannot use particle system wrap if distributing colors manually, it also wraps rendering which does not look good)
  for (int32_t i = (int32_t)PartSys->usedParticles - 1; i >= 0; i--) { // check from the back, last particle wraps first, multiple particles can overrun per frame
    if (PartSys->particles[i].x > PartSys->maxX + PS_P_RADIUS_1D + PartSys->advPartProps[i].size) { // wrap it around
      uint32_t nextindex = (i + 1) % PartSys->usedParticles;
      PartSys->particles[i].x = PartSys->particles[nextindex].x - (int)SEGENV.step;
      if(SEGMENT.check1) // playful mode, vary size
        PartSys->advPartProps[i].size = max(1 + (SEGMENT.custom1 >> 1), ((int(sin16_t(strip.now << 1) + 32767)) >> 8)); // cycle size
      if (SEGMENT.custom2 < 255)
        PartSys->particles[i].hue = PartSys->particles[nextindex].hue - huestep;
      else
        PartSys->particles[i].hue = hw_random16();
    }
    PartSys->particles[i].ttl = 300; // reset ttl, cannot use perpetual because memmanager can change pointer at any time
  }

  if (SEGMENT.check1) { // playful mode, changes hue, size, speed, density dynamically
    int8_t* huedir = reinterpret_cast<int8_t *>(PartSys->PSdataEnd);  //assign data pointer
    int8_t* stepdir = reinterpret_cast<int8_t *>(PartSys->PSdataEnd + 1);
    if(*stepdir == 0) *stepdir = 1; // initialize directions
    if(*huedir == 0) *huedir = 1;
    if (SEGENV.step >= (PartSys->advPartProps[0].size + PS_P_RADIUS_1D * 4) + PartSys->maxX / numParticles)
      *stepdir = -1; // increase density (decrease space between particles)
    else if (SEGENV.step <= (PartSys->advPartProps[0].size >> 1) + ((PartSys->maxX / numParticles)))
      *stepdir = 1; // decrease density
    if (SEGENV.aux1 > 512)
      *huedir = -1;
    else if (SEGENV.aux1 < 50)
      *huedir = 1;
    if (SEGMENT.call % (1024 / (1 + (SEGMENT.speed >> 2))) == 0)
      SEGENV.aux1 += *huedir;
    int8_t globalhuestep = 0; // global hue increment
    if (SEGMENT.call % (1 + (int(sin16_t(strip.now) + 32767) >> 12))  == 0)
      globalhuestep = 2; // global hue change to add some color variation
    if ((SEGMENT.call & 0x1F) == 0)
      SEGENV.step += *stepdir; // change density
    for(uint32_t i = 0; i < PartSys->usedParticles; i++) {
      PartSys->particles[i].hue -= globalhuestep; // shift global hue (both directions)
      PartSys->particles[i].vx = 1 + (SEGMENT.speed >> 2) + ((int32_t(sin16_t(strip.now >> 1) + 32767) * (SEGMENT.speed >> 2)) >> 16);
    }
  }

  PartSys->update(); // update and render
}
static const char _data_FX_MODE_PS_CHASE[] PROGMEM = "PS Chase@!,Density,Size,Hue,Blur,Playful,,Position Color;,!;!;1;pal=11,sx=50,c2=5,c3=0";

/*
  Particle Fireworks Starburst replacement (smoother rendering, more settings)
  Uses palette for particle color
  by DedeHai (Damian Schneider)
*/
void mode_particleStarburst(void) {
  ParticleSystem1D *PartSys = nullptr;

  if (SEGMENT.call == 0) { // initialization
    if (!initParticleSystem1D(PartSys, 1, 200, 0, true)) // init
      FX_FALLBACK_STATIC; // allocation failed or is single pixel
    PartSys->setKillOutOfBounds(true);
    PartSys->enableParticleCollisions(true, 200);
    PartSys->sources[0].source.ttl = 1; // set initial standby time
    PartSys->sources[0].sat = 0; // emitted particles start out white
  }
  else
    PartSys = reinterpret_cast<ParticleSystem1D *>(SEGENV.data); // if not first call, just set the pointer to the PS
  if (PartSys == nullptr)
    FX_FALLBACK_STATIC; // something went wrong, no data!

  // Particle System settings
  PartSys->updateSystem(); // update system properties (dimensions and data pointers)
  PartSys->setMotionBlur(SEGMENT.custom2); // anable motion blur
  PartSys->setGravity(SEGMENT.check1 * 8); // enable gravity

  if (PartSys->sources[0].source.ttl-- == 0) { // stanby time elapsed TODO: make it a timer?
    uint32_t explosionsize = 4 + hw_random16(SEGMENT.intensity >> 2);
    PartSys->sources[0].source.hue = hw_random16();
    PartSys->sources[0].var = 10 + (explosionsize << 1);
    PartSys->sources[0].minLife = 150;
    PartSys->sources[0].maxLife = 300;
    PartSys->sources[0].source.x = hw_random(PartSys->maxX); //random explosion position
    PartSys->sources[0].source.ttl = 10 + hw_random16(255 - SEGMENT.speed);
    PartSys->sources[0].size = SEGMENT.custom1; // Fragment size
    PartSys->sources[0].sourceFlags.collide = SEGMENT.check3;
    for (uint32_t e = 0; e < explosionsize; e++) { // emit particles
      if (SEGMENT.check2)
        PartSys->sources[0].source.hue = hw_random16(); //random color for each particle
      PartSys->sprayEmit(PartSys->sources[0]); //emit a particle
    }
  }
  //shrink all particles
  for (uint32_t i = 0; i < PartSys->usedParticles; i++) {
    if (PartSys->advPartProps[i].size)
      PartSys->advPartProps[i].size --;
    if (PartSys->advPartProps[i].sat < 250)
      PartSys->advPartProps[i].sat += 2 + (SEGMENT.custom3 >> 3);
  }

  if (SEGMENT.call % 5 == 0) {
    PartSys->applyFriction(1); //slow down particles
  }

  PartSys->update(); // update and render
}
static const char _data_FX_MODE_PS_STARBURST[] PROGMEM = "PS Starburst@Chance,Fragments,Size,Blur,Cooling,Gravity,Colorful,Push;,!;!;1;pal=52,sx=150,ix=150,c1=120,c2=0,c3=21";

/*
  Particle based 1D GEQ effect, each frequency bin gets an emitter, distributed over the strip
  Uses palette for particle color
  by DedeHai (Damian Schneider)
*/
void mode_particle1DGEQ(void) {
  ParticleSystem1D *PartSys = nullptr;
  uint32_t numSources;
  uint32_t i;

  if (SEGMENT.call == 0) { // initialization
    if (!initParticleSystem1D(PartSys, 16, 255, 0, true)) // init, no additional data needed
      FX_FALLBACK_STATIC; // allocation failed or is single pixel
  }
  else
    PartSys = reinterpret_cast<ParticleSystem1D *>(SEGENV.data); // if not first call, just set the pointer to the PS
  if (PartSys == nullptr)
    FX_FALLBACK_STATIC; // something went wrong, no data!

  // Particle System settings
  PartSys->updateSystem(); // update system properties (dimensions and data pointers)
  numSources = PartSys->numSources;
  PartSys->setMotionBlur(SEGMENT.custom2); // anable motion blur

  uint32_t spacing = PartSys->maxX / numSources;
  for (i = 0; i < numSources; i++) {
    PartSys->sources[i].source.hue = i * 16; // hw_random16();   //TODO: make adjustable, maybe even colorcycle?
    PartSys->sources[i].var = SEGMENT.speed >> 2;
    PartSys->sources[i].minLife = 180 + (SEGMENT.intensity >> 1);
    PartSys->sources[i].maxLife = 240 + SEGMENT.intensity;
    PartSys->sources[i].sat = 255;
    PartSys->sources[i].size = SEGMENT.custom1;
    PartSys->sources[i].source.x = (spacing >> 1) + spacing * i; //distribute evenly
  }

  for (i = 0; i < PartSys->usedParticles; i++) {
    if (PartSys->particles[i].ttl > 20) PartSys->particles[i].ttl -= 20; //ttl is linked to brightness, this allows to use higher brightness but still a short lifespan
    else PartSys->particles[i].ttl = 0;
  }

  um_data_t *um_data = getAudioData();
  uint8_t *fftResult = (uint8_t *)um_data->u_data[2]; // 16 bins with FFT data, log mapped already, each band contains frequency amplitude 0-255

  //map the bands into 16 positions on x axis, emit some particles according to frequency loudness
  i = 0;
  uint32_t bin = hw_random16(numSources); //current bin , start with random one to distribute available particles fairly
  uint32_t threshold = 300 - SEGMENT.intensity;

  for (i = 0; i < numSources; i++) {
    bin++;
    bin = bin % numSources;
    uint32_t emitparticle = 0;
    // uint8_t emitspeed = ((uint32_t)fftResult[bin] * (uint32_t)SEGMENT.speed) >> 10; // emit speed according to loudness of band (127 max!)
    if (fftResult[bin] > threshold) {
      emitparticle = 1;
    }
    else if (fftResult[bin] > 0) { // band has low volue
      uint32_t restvolume = ((threshold - fftResult[bin]) >> 2) + 2;
      if (hw_random() % restvolume == 0) {
        emitparticle = 1;
      }
    }

    if (emitparticle)
      PartSys->sprayEmit(PartSys->sources[bin]);
  }
  //TODO: add color control?

  PartSys->update(); // update and render
}
static const char _data_FX_MODE_PS_1D_GEQ[] PROGMEM = "PS GEQ 1D@Speed,!,Size,Blur,,,,;,!;!;1f;pal=0,sx=50,ix=200,c1=0,c2=0,c3=0,o1=1,o2=1";

/*
  Particle based Fire effect
  Uses palette for particle color
  by DedeHai (Damian Schneider)
*/
void mode_particleFire1D(void) {
  ParticleSystem1D *PartSys = nullptr;

  if (SEGMENT.call == 0) { // initialization
    if (!initParticleSystem1D(PartSys, 5)) // init
      FX_FALLBACK_STATIC; // allocation failed or is single pixel
    PartSys->setKillOutOfBounds(true);
    PartSys->setParticleSize(1);
  }
  else
    PartSys = reinterpret_cast<ParticleSystem1D *>(SEGENV.data); // if not first call, just set the pointer to the PS
  if (PartSys == nullptr)
    FX_FALLBACK_STATIC; // something went wrong, no data!

  // Particle System settings
  PartSys->updateSystem(); // update system properties (dimensions and data pointers)
  PartSys->setMotionBlur(128 + (SEGMENT.custom2 >> 1)); // enable motion blur
  PartSys->setColorByAge(true);
  uint32_t emitparticles = 1;
  uint32_t j = hw_random16();
  for (uint i = 0; i < 3; i++) { // 3 base flames
    if (PartSys->sources[i].source.ttl > 50)
      PartSys->sources[i].source.ttl -= 10; // TODO: in 2D making the source fade out slow results in much smoother flames, need to check if it can be done the same
    else
      PartSys->sources[i].source.ttl = 100 + hw_random16(200);
  }
  for (uint i = 0; i < PartSys->numSources; i++) {
    j = (j + 1) % PartSys->numSources;
    PartSys->sources[j].source.x = 0;
    PartSys->sources[j].var = 2 + (SEGMENT.speed >> 4);
    // base flames
    if (j > 2) {
      PartSys->sources[j].minLife = 150 + SEGMENT.intensity + (j << 2); // TODO: in 2D, min life is maxlife/2 and that looks very nice
      PartSys->sources[j].maxLife = 200 + SEGMENT.intensity + (j << 3);
      PartSys->sources[j].v = (SEGMENT.speed >> (2 + (j << 1)));
      if (emitparticles) {
        emitparticles--;
        PartSys->sprayEmit(PartSys->sources[j]); // emit a particle
      }
    }
    else {
      PartSys->sources[j].minLife = PartSys->sources[j].source.ttl + SEGMENT.intensity;
      PartSys->sources[j].maxLife = PartSys->sources[j].minLife + 50;
      PartSys->sources[j].v = SEGMENT.speed >> 2;
      if (SEGENV.call & 0x01) // every second frame
        PartSys->sprayEmit(PartSys->sources[j]); // emit a particle
    }
  }

  for (uint i = 0; i < PartSys->usedParticles; i++) {
    PartSys->particles[i].x += PartSys->particles[i].ttl >> 7; // 'hot' particles are faster, apply some extra velocity
    if (PartSys->particles[i].ttl > 3 + ((255 - SEGMENT.custom1) >> 1))
      PartSys->particles[i].ttl -= map(SEGMENT.custom1, 0, 255, 1, 3); // age faster
  }

  PartSys->update(); // update and render
}
static const char _data_FX_MODE_PS_FIRE1D[] PROGMEM = "PS Fire 1D@!,!,Cooling,Blur;,!;!;1;pal=35,sx=100,ix=50,c1=80,c2=100,c3=28,o1=1,o2=1";

/*
  Particle based AR effect, swoop particles along the strip with selected frequency loudness
  by DedeHai (Damian Schneider)
*/
void mode_particle1DsonicStream(void) {
  ParticleSystem1D *PartSys = nullptr;

  if (SEGMENT.call == 0) { // initialization
    if (!initParticleSystem1D(PartSys, 1, 255, 0, true)) // init, no additional data needed
      FX_FALLBACK_STATIC; // allocation failed or is single pixel
    PartSys->setKillOutOfBounds(true);
    PartSys->sources[0].source.x = 0; // at start
    //PartSys->sources[1].source.x = PartSys->maxX; // at end
    PartSys->sources[0].var = 0;//SEGMENT.custom1 >> 3;
  }
  else
    PartSys = reinterpret_cast<ParticleSystem1D *>(SEGENV.data); // if not first call, just set the pointer to the PS
  if (PartSys == nullptr)
    FX_FALLBACK_STATIC; // something went wrong, no data!

  // Particle System settings
  PartSys->updateSystem(); // update system properties (dimensions and data pointers)
  PartSys->setMotionBlur(20 + (SEGMENT.custom2 >> 1)); // anable motion blur
  PartSys->setSmearBlur(200); // smooth out the edges
  PartSys->sources[0].v = 5 + (SEGMENT.speed >> 2);

  // FFT processing
  um_data_t *um_data = getAudioData();
  uint8_t *fftResult = (uint8_t *)um_data->u_data[2]; // 16 bins with FFT data, log mapped already, each band contains frequency amplitude 0-255
  uint32_t loudness;
  uint32_t baseBin = SEGMENT.custom3 >> 1; // 0 - 15 map(SEGMENT.custom3, 0, 31, 0, 14);

  loudness = fftResult[baseBin];// + fftResult[baseBin + 1];
  int mids = 0;
  if (SEGMENT.check1) mids = sqrt32_bw((int)fftResult[5] + (int)fftResult[6] + (int)fftResult[7] + (int)fftResult[8] + (int)fftResult[9] + (int)fftResult[10]); // average the mids, bin 5 is ~500Hz, bin 10 is ~2kHz (see audio_reactive.h)
  if (baseBin > 12)
    loudness = loudness << 2; // double loudness for high frequencies (better detecion)

  uint32_t threshold = 140 - (SEGMENT.intensity >> 1);
  if (SEGMENT.check2) { // enable low pass filter for dynamic threshold
    SEGMENT.step = (SEGMENT.step * 31500 + loudness * (32768 - 31500)) >> 15; // low pass filter for simple beat detection: add average to base threshold
    threshold = 20 + (threshold >> 1) + SEGMENT.step; // add average to threshold
  }

  // color
  uint32_t hueincrement = (SEGMENT.custom1 >> 3); // 0-31
  PartSys->sources[0].sat = SEGMENT.custom1 > 0 ? 255 : 0; // color slider at zero: set to white
  PartSys->setColorByPosition(SEGMENT.custom1 == 255);

  // particle manipulation
  for (uint32_t i = 0; i < PartSys->usedParticles; i++) {
    if (PartSys->sources[0].sourceFlags.perpetual == false) { // age faster if not perpetual
      if (PartSys->particles[i].ttl > 2) {
        PartSys->particles[i].ttl -= 2; //ttl is linked to brightness, this allows to use higher brightness but still a short lifespan
      }
      else PartSys->particles[i].ttl = 0;
    }
    if (SEGMENT.check1) { // modulate colors by mid frequencies
      PartSys->particles[i].hue += (mids * perlin8(PartSys->particles[i].x << 2, SEGMENT.step << 2)) >> 9; // color by perlin noise from mid frequencies
    }
  }

  if (loudness > threshold) {
    SEGMENT.aux0 += hueincrement; // change color
    PartSys->sources[0].minLife = 100 + (((unsigned)SEGMENT.intensity * loudness * loudness) >> 13);
    PartSys->sources[0].maxLife = PartSys->sources[0].minLife;
    PartSys->sources[0].source.hue = SEGMENT.aux0;
    PartSys->sources[0].size = SEGMENT.speed;
    if (PartSys->particles[SEGMENT.aux1].x > 3 * PS_P_RADIUS_1D || PartSys->particles[SEGMENT.aux1].ttl == 0) { // only emit if last particle is far enough away or dead
      int partindex = PartSys->sprayEmit(PartSys->sources[0]); // emit a particle
      if (partindex >= 0) SEGMENT.aux1 = partindex; // track last emitted particle
    }
  }
  else loudness = 0; // required for push mode

  PartSys->update(); // update and render (needs to be done before manipulation for initial particle spacing to be right)

  if (SEGMENT.check3) { // push mode
    PartSys->sources[0].sourceFlags.perpetual = true; // emitted particles dont age
    PartSys->applyFriction(1); //slow down particles
    int32_t movestep = (((int)SEGMENT.speed + 2) * loudness) >> 10;
    if (movestep) {
      for (uint32_t i = 0; i < PartSys->usedParticles; i++) {
        if (PartSys->particles[i].ttl) {
          PartSys->particles[i].x += movestep; // push particles
          PartSys->particles[i].vx = 10 + (SEGMENT.speed >> 4) ; // give particles some speed for smooth movement (friction will slow them down)
        }
      }
    }
  }
  else {
    PartSys->sources[0].sourceFlags.perpetual = false; // emitted particles age
    // move all particles (again) to allow faster speeds
    for (uint32_t i = 0; i < PartSys->usedParticles; i++) {
      if (PartSys->particles[i].vx == 0)
        PartSys->particles[i].vx = PartSys->sources[0].v; // move static particles (after disabling push mode)
      PartSys->particleMoveUpdate(PartSys->particles[i], PartSys->particleFlags[i], nullptr, &PartSys->advPartProps[i]);
    }
  }
}
static const char _data_FX_MODE_PS_SONICSTREAM[] PROGMEM = "PS Sonic Stream@!,!,Color,Blur,Bin,Mod,Filter,Push;,!;!;1f;c3=0,o2=1";


/*
  Particle based AR effect, creates exploding particles on beats
  by DedeHai (Damian Schneider)
*/
void mode_particle1DsonicBoom(void) {
  ParticleSystem1D *PartSys = nullptr;
  if (SEGMENT.call == 0) { // initialization
    if (!initParticleSystem1D(PartSys, 1, 255, 0, true)) // init, no additional data needed
      FX_FALLBACK_STATIC; // allocation failed or is single pixel
    PartSys->setKillOutOfBounds(true);
  }
  else
    PartSys = reinterpret_cast<ParticleSystem1D *>(SEGENV.data); // if not first call, just set the pointer to the PS
  if (PartSys == nullptr)
    FX_FALLBACK_STATIC; // something went wrong, no data!

  // Particle System settings
  PartSys->updateSystem(); // update system properties (dimensions and data pointers)
  PartSys->setMotionBlur(180 * SEGMENT.check3);
  PartSys->setSmearBlur(64 * SEGMENT.check3);
  PartSys->sources[0].var = map(SEGMENT.speed, 0, 255, 10, 127);

  // FFT processing
  um_data_t *um_data = getAudioData();
  uint8_t *fftResult = (uint8_t *)um_data->u_data[2]; // 16 bins with FFT data, log mapped already, each band contains frequency amplitude 0-255
  uint32_t loudness;
  uint32_t baseBin = SEGMENT.custom3 >> 1; // 0 - 15 map(SEGMENT.custom3, 0, 31, 0, 14);
  loudness = fftResult[baseBin];// + fftResult[baseBin + 1];
  int mids = 0;
  if (SEGMENT.check1) mids = sqrt32_bw((int)fftResult[5] + (int)fftResult[6] + (int)fftResult[7] + (int)fftResult[8] + (int)fftResult[9] + (int)fftResult[10]); // average the mids, bin 5 is ~500Hz, bin 10 is ~2kHz (see audio_reactive.h)

  if (baseBin > 12)
    loudness = loudness << 2; // double loudness for high frequencies (better detecion)
  uint32_t threshold = 150 - (SEGMENT.intensity >> 1);
  if (SEGMENT.check2) { // enable low pass filter for dynamic threshold
    SEGMENT.step = (SEGMENT.step * 31500 + loudness * (32768 - 31500)) >> 15; // low pass filter for simple beat detection: add average to base threshold
    threshold = 20 + (threshold >> 1) + SEGMENT.step; // add average to threshold
  }

  // particle manipulation
  for (uint32_t i = 0; i < PartSys->usedParticles; i++) {
    if (SEGMENT.check1) { // modulate colors by mid frequencies
      PartSys->particles[i].hue += (mids * perlin8(PartSys->particles[i].x << 2, SEGMENT.step << 2)) >> 9; // color by perlin noise from mid frequencies
    }
    if (PartSys->particles[i].ttl > 16) {
      PartSys->particles[i].ttl -= 16; //ttl is linked to brightness, this allows to use higher brightness but still a (very) short lifespan
    }
  }

  if (loudness > threshold) {
    if (SEGMENT.aux1 == 0) { // edge detected, code only runs once per "beat"
      // update position
      if (SEGMENT.custom2 < 128) // fixed position
        PartSys->sources[0].source.x = map(SEGMENT.custom2, 0, 127, 0, PartSys->maxX);
      else if (SEGMENT.custom2 < 255) { // advances on each "beat"
        int32_t step = PartSys->maxX / (((270 - SEGMENT.custom2) >> 3)); // step: 2 - 33 steps for full segment width
        PartSys->sources[0].source.x = (PartSys->sources[0].source.x + step) % PartSys->maxX;
        if (PartSys->sources[0].source.x < step) // align to be symmetrical by making the first position half a step from start
          PartSys->sources[0].source.x = step >> 1;
      }
      else // position set to max, use random postion per beat
        PartSys->sources[0].source.x = hw_random(PartSys->maxX);

      // update color
      //PartSys->setColorByPosition(SEGMENT.custom1 == 255);     // color slider at max: particle color by position
      PartSys->sources[0].sat = SEGMENT.custom1 > 0 ? 255 : 0; // color slider at zero: set to white
      if (SEGMENT.custom1 == 255) // emit color by position
        SEGMENT.aux0 = map(PartSys->sources[0].source.x , 0, PartSys->maxX, 0, 255);
      else if (SEGMENT.custom1 > 0)
        SEGMENT.aux0 += (SEGMENT.custom1 >> 1); // change emit color per "beat"
    }
    SEGMENT.aux1 = 1; // track edge detection

    PartSys->sources[0].minLife = 200;
    PartSys->sources[0].maxLife = PartSys->sources[0].minLife + (((unsigned)SEGMENT.intensity * loudness * loudness) >> 13);
    PartSys->sources[0].source.hue = SEGMENT.aux0;
    uint32_t explosionsize = 4 + (PartSys->maxXpixel >> 2);
    explosionsize = hw_random16((explosionsize * loudness) >> 10);
    for (uint32_t e = 0; e < explosionsize; e++) { // emit explosion particles
        PartSys->sprayEmit(PartSys->sources[0]); // emit a particle
      }
  }
  else
    SEGMENT.aux1 = 0; // reset edge detection

  PartSys->update(); // update and render (needs to be done before manipulation for initial particle spacing to be right)
}
static const char _data_FX_MODE_PS_SONICBOOM[] PROGMEM = "PS Sonic Boom@!,!,Color,Position,Bin,Mod,Filter,Blur;,!;!;1f;c2=63,c3=0,o2=1";

/*
Particles bound by springs
by DedeHai (Damian Schneider)
*/
void mode_particleSpringy(void) {
  ParticleSystem1D *PartSys = nullptr;
  if (SEGMENT.call == 0) { // initialization
    if (!initParticleSystem1D(PartSys, 1, 128, 0, true)) // init with advanced properties (used for spring forces)
      FX_FALLBACK_STATIC; // allocation failed or is single pixel
    SEGENV.aux0 = SEGENV.aux1 = 0xFFFF; // invalidate settings
  }
  else
    PartSys = reinterpret_cast<ParticleSystem1D *>(SEGENV.data); // if not first call, just set the pointer to the PS
  if (PartSys == nullptr)
    FX_FALLBACK_STATIC; // something went wrong, no data!
  // Particle System settings
  PartSys->updateSystem(); // update system properties (dimensions and data pointers)
  PartSys->setMotionBlur(220 * SEGMENT.check1); // anable motion blur
  PartSys->setSmearBlur(50); // smear a little
  PartSys->setUsedParticles(map(SEGMENT.custom1, 0, 255, 30 >> SEGMENT.check2, 255  >> (SEGMENT.check2*2))); // depends on density and particle size
  //PartSys->enableParticleCollisions(true, 140); // enable particle collisions, can not be set too hard or impulses will not strech the springs if soft.
  int32_t springlength = PartSys->maxX / (PartSys->usedParticles); // spring length (spacing between particles)
  int32_t springK = map(SEGMENT.speed, 0, 255, 5, 35); // spring constant (stiffness)

  uint32_t settingssum = SEGMENT.custom1 + SEGMENT.check2;
  PartSys->setParticleSize(SEGMENT.check2 ? 120 : 1); // large or small particles

  if (SEGENV.aux0 != settingssum) { // number of particles changed, update distribution
    for (int32_t i = 0; i < (int32_t)PartSys->usedParticles; i++) {
      PartSys->advPartProps[i].sat = 255; // full saturation
      //PartSys->particleFlags[i].collide = true; // enable collision for particles -> results in chaos, removed for now
      PartSys->particles[i].x = (i+1) * ((PartSys->maxX) / (PartSys->usedParticles)); // distribute
      //PartSys->particles[i].vx = 0; //reset speed
      //PartSys->advPartProps[i].size = SEGMENT.check2 ? 190 : 2; // set size, small or big -> use global size
    }
    SEGENV.aux0 = settingssum;
  }
  int dxlimit = (2 + ((255 - SEGMENT.speed) >> 5)) * springlength; // limit for spring length to avoid overstretching

  int springforce[PartSys->usedParticles]; // spring forces
  memset(springforce, 0, PartSys->usedParticles * sizeof(int32_t)); // reset spring forces

  // calculate spring forces and limit particle positions
  if (PartSys->particles[0].x < -springlength)
    PartSys->particles[0].x = -springlength; // limit the spring length
  else if (PartSys->particles[0].x > dxlimit)
    PartSys->particles[0].x = dxlimit; // limit the spring length
  springforce[0] += ((springlength >> 1) - (PartSys->particles[0].x)) * springK; // first particle anchors to x=0

  for (uint32_t i = 1; i < PartSys->usedParticles; i++) {
    // reorder particles if they are out of order to prevent chaos
    if (PartSys->particles[i].x < PartSys->particles[i-1].x)
        std::swap(PartSys->particles[i].x, PartSys->particles[i-1].x); // swap particle positions to maintain order
    int dx = PartSys->particles[i].x - PartSys->particles[i-1].x; // distance, always positive
    if (dx > dxlimit) { // limit the spring length
      PartSys->particles[i].x = PartSys->particles[i-1].x + dxlimit;
      dx = dxlimit;
    }
    int dxleft = (springlength - dx); // offset from spring resting position
    springforce[i] += dxleft * springK;
    springforce[i-1] -= dxleft * springK;
    if (i == (PartSys->usedParticles - 1)) {
     if (PartSys->particles[i].x >= PartSys->maxX + springlength)
        PartSys->particles[i].x = PartSys->maxX + springlength;
      int dxright = (springlength >> 1) - (PartSys->maxX - PartSys->particles[i].x); // last particle anchors to x=maxX
      springforce[i] -= dxright * springK;
    }
  }
  // apply spring forces to particles
  bool dampenoscillations = (SEGMENT.call % (9 - (SEGMENT.speed >> 5))) == 0; // dampen oscillation if particles are slow, more damping on stiffer springs
  for (uint32_t i = 0; i < PartSys->usedParticles; i++) {
    springforce[i] = springforce[i] / 64; // scale spring force (cannot use shifts because of negative values)
    int maxforce = 120; // limit spring force
    springforce[i] = springforce[i] > maxforce ? maxforce : springforce[i] < -maxforce ? -maxforce : springforce[i]; // limit spring force
    PartSys->applyForce(PartSys->particles[i], springforce[i], PartSys->advPartProps[i].forcecounter);
    //dampen slow particles to avoid persisting oscillations on higher stiffness
    if (dampenoscillations) {
      if (abs(PartSys->particles[i].vx) < 3 && abs(springforce[i]) < (springK >> 2))
        PartSys->particles[i].vx = (PartSys->particles[i].vx * 254) / 256; // take out some energy
    }
    PartSys->particles[i].ttl = 300; // reset ttl, cannot use perpetual
  }

  if (SEGMENT.call % ((65 - ((SEGMENT.intensity * (1 + (SEGMENT.speed>>3))) >> 7))) == 0) // more damping for higher stiffness
    PartSys->applyFriction((SEGMENT.intensity >> 2));

  // add a small resetting force so particles return to resting position even under high damping
  for (uint32_t i = 1; i < PartSys->usedParticles - 1; i++) {
    int restposition = (springlength >> 1) + i * springlength; // resting position
    int dx = restposition - PartSys->particles[i].x; // distance, always positive
    PartSys->applyForce(PartSys->particles[i], dx > 0 ? 1 : (dx < 0 ? -1 : 0), PartSys->advPartProps[i].forcecounter);
  }

  // Modes
  if (SEGMENT.check3) { // use AR, custom 3 becomes frequency band to use, applies velocity to center particle according to loudness
    um_data_t *um_data = getAudioData();
    uint8_t *fftResult = (uint8_t *)um_data->u_data[2]; // 16 bins with FFT data, log mapped already, each band contains frequency amplitude 0-255
    uint32_t baseBin = map(SEGMENT.custom3, 0, 31, 0, 14);
    uint32_t loudness = fftResult[baseBin] + fftResult[baseBin+1];
    uint32_t threshold = 80; //150 - (SEGMENT.intensity >> 1);
    if (loudness > threshold) {
        int offset = (PartSys->maxX >> 1) - PartSys->particles[PartSys->usedParticles>>1].x; // offset from center
        if (abs(offset) < PartSys->maxX >> 5) // push particle around in center sector
          PartSys->particles[PartSys->usedParticles>>1].vx = ((PartSys->particles[PartSys->usedParticles>>1].vx > 0 ? 1 : -1)) * (loudness >> 3);
    }
  }
  else{
    if (SEGMENT.custom3 <= 10) { // periodic pulse: 0-5 apply at start, 6-10 apply at center
      if (strip.now > SEGMENT.step) {
        int speed = (SEGMENT.custom3 > 5) ? (SEGMENT.custom3 - 6) : SEGMENT.custom3;
        SEGMENT.step = strip.now + 7500 - ((SEGMENT.speed << 3) + (speed << 10));
        int amplitude = 40 + (SEGMENT.custom1 >> 2);
        int index = (SEGMENT.custom3 > 5) ? (PartSys->usedParticles / 2) : 0; // center or start particle
        PartSys->particles[index].vx += amplitude;
      }
    }
    else if (SEGMENT.custom3 <= 30) { // sinusoidal wave: 11-20 apply at start, 21-30 apply at center
      int index = (SEGMENT.custom3 > 20) ? (PartSys->usedParticles / 2) : 0; // center or start particle
      int restposition = 0;
      if (index > 0) restposition = PartSys->maxX >> 1; // center
      //int amplitude = 5 + (SEGMENT.speed >> 3) + (SEGMENT.custom1 >> 2); // amplitude depends on density
      int amplitude = 5 + (SEGMENT.custom1 >> 2); // amplitude depends on density
      int speed = SEGMENT.custom3 - 10 - (index ? 10 : 0); // map 11-20 and 21-30 to 1-10
      int phase = strip.now * ((1 + (SEGMENT.speed >> 4)) * speed);
      if (SEGMENT.check2) amplitude <<= 1; // double amplitude for XL particles
      PartSys->particles[index].x = restposition + ((sin16_t(phase) * amplitude) >> 12); // apply position
    }
    else {
      if (hw_random16() < 656) { // ~1% chance to add a pulse
        int amplitude = 60;
        if (SEGMENT.check2) amplitude <<= 1; // double amplitude for XL particles
        PartSys->particles[PartSys->usedParticles >> 1].vx += hw_random16(amplitude << 1) - amplitude; // apply acceleration
      }
    }
  }

  for (uint32_t i = 0; i < PartSys->usedParticles; i++) {
    if (SEGMENT.custom2 == 255) { // map speed to hue
       int speedclr = ((int8_t(abs(PartSys->particles[i].vx))) >> 2) << 4; // scale for greater color variation, dump small values to avoid flickering
       //int speed = PartSys->particles[i].vx << 2; // +/- 512
       if (speedclr > 240) speedclr = 240; // limit color to non-wrapping part of palette
       PartSys->particles[i].hue = speedclr;
    }
    else if (SEGMENT.custom2 > 0)
      PartSys->particles[i].hue = i * (SEGMENT.custom2 >> 2); // gradient distribution
    else {
      // map hue to particle density
      int deviation;
      if (i == 0) // First particle: measure density based on distance to anchor point
        deviation = springlength/2 - PartSys->particles[i].x;
      else if (i == PartSys->usedParticles - 1) // Last particle: measure density based on distance to right boundary
        deviation = springlength/2 - (PartSys->maxX - PartSys->particles[i].x);
      else {
        // Middle particles: average of compression/expansion from both sides
        int leftDx = PartSys->particles[i].x - PartSys->particles[i-1].x;
        int rightDx = PartSys->particles[i+1].x - PartSys->particles[i].x;
        int avgDistance = (leftDx + rightDx) >> 1;
        if (avgDistance < 0) avgDistance = 0; // avoid negative distances (not sure why this happens)
        deviation = (springlength - avgDistance);
      }
      deviation = constrain(deviation, -127, 112); // limit deviation to -127..112 (do not go intwo wrapping part of palette)
      PartSys->particles[i].hue = 127 + deviation; // map density to hue
    }
  }
  PartSys->update(); // update and render
}
static const char _data_FX_MODE_PS_SPRINGY[] PROGMEM = "PS Springy@Stiffness,Damping,Density,Hue,Mode,Smear,XL,AR;,!;!;1f;pal=54,c2=0,c3=23";

#endif // WLED_DISABLE_PARTICLESYSTEM1D

/*
 * Slow Transition effect
 * Displays the currently selected palette/color with a very slow transition
 * speed slider controls the number of minutes for the transition (0 = 10s)
 * by DedeHai
 */
typedef struct SlowTransitionData {
  CRGBPalette16 startPalette;        // initial palette
  CRGBPalette16 currentPalette;      // blended palette for current frame, need permanent storage so we can start from this if target changes mid transition
  CRGBPalette16 endPalette;          // target palette
  uint8_t startWhite;
  uint8_t currentWhite;
  uint8_t endWhite;
  uint8_t startCCT;
  uint8_t currentCCT;
  uint8_t endCCT;
} slow_transition_data;

void mode_slow_transition(void) {
  // aliases
  uint32_t* startTime = &SEGMENT.step;  // use step to store start time of transition
  uint16_t* stepsDone = &SEGMENT.aux0;
  uint16_t* startSpeed = &SEGMENT.aux1; // speed setting at the start of the transition, used to detect changes

  size_t dataSize = sizeof(slow_transition_data);
  if (!SEGMENT.allocateData(dataSize)) FX_FALLBACK_STATIC;
  slow_transition_data* data = reinterpret_cast<slow_transition_data*>(SEGMENT.data);
  // Note: compare currentCCT (not endCCT). SEGMENT.cct is set to currentCCT at the end of each call, if they differ, it was changed externally
  bool changed = (data->endPalette != SEGPALETTE || *startSpeed != SEGMENT.speed || data->endWhite != W(SEGCOLOR(0)) || data->currentCCT != SEGMENT.cct); // detect changes in target color or speed setting

  // (re) init
  if (changed || SEGMENT.call == 0) {
    if (SEGMENT.call == 0) {
      data->startPalette = SEGPALETTE;
      data->currentPalette = SEGPALETTE;
      data->endPalette = SEGPALETTE;
      data->startWhite = data->currentWhite = data->endWhite = W(SEGCOLOR(0));
      data->startCCT = data->currentCCT = data->endCCT = SEGMENT.cct;
      *stepsDone = 0xFFFF; // set to max, fading will start once a change is detected
    }
    else {
      data->startPalette = data->currentPalette;
      data->endPalette = SEGPALETTE;
      data->startWhite = data->currentWhite;
      data->endWhite = W(SEGCOLOR(0));
      data->startCCT = data->currentCCT;
      data->endCCT = SEGMENT.cct;
      *stepsDone = 0; // reset counter
    }
    *startSpeed = SEGMENT.speed;
    *startTime = millis(); // set start time note: intentionally not using strip.now as this is based on real time
  }

  uint32_t totalSteps = SEGMENT.check2 ? 16 * 255 : 255;
  uint32_t duration = (SEGMENT.speed == 0) ? 10000 : (uint32_t)SEGMENT.speed * 60000; // 10s if zero (good for testing), otherwise map 1-255 to 1-255 minutes
  uint32_t elapsed = millis() - *startTime; // note: will overflow after ~50 days if just left alone (edge case unhandled)
  uint32_t expectedSteps = (uint64_t)elapsed * totalSteps / duration;
  expectedSteps = min(expectedSteps, totalSteps); // limit to total steps

  if (*stepsDone > expectedSteps)
    *stepsDone = expectedSteps;// in case sweep was disabled mid transition

  if (*stepsDone < expectedSteps) {
    *stepsDone = expectedSteps; // jump to expected steps to make sure timing is correct (need up to 4080 frames, at 20fps that is ~200 seconds)
    uint8_t blendAmount;
    if (SEGMENT.check2) {
      // sweep: one palette entry at a time
      uint8_t i = *stepsDone % 16;
      blendAmount  = *stepsDone / 16;
      data->currentPalette[i] = CRGB(color_blend(CRGBW(data->startPalette[i]), CRGBW(data->endPalette[i]), blendAmount));
    } else {
      // full palette at once
      blendAmount = (uint8_t)*stepsDone;
      for (uint8_t i = 0; i < 16; i++) {
        data->currentPalette[i] = CRGB(color_blend(CRGBW(data->startPalette[i]), CRGBW(data->endPalette[i]), blendAmount));
      }
    }
    data->currentWhite = (data->startWhite * (255 - blendAmount) + data->endWhite * blendAmount) / 255;
    data->currentCCT = (data->startCCT * (255 - blendAmount) + data->endCCT * blendAmount) / 255;
    if (*stepsDone >= totalSteps) {
      // transition complete, apply end palette
      data->currentPalette = data->endPalette; // set to end palette (sweep may not have set all entries)
      data->currentWhite = data->endWhite;
      data->currentCCT = data->endCCT;
    }
  }
  // display current palette (plus white) over segment
  for (unsigned i = 0; i < SEGLEN; i++) {
    uint8_t paletteIndex = (i * 255) / SEGLEN;
    CRGBW palcol = ColorFromPalette(data->currentPalette, paletteIndex, 255, LINEARBLEND_NOWRAP);
    palcol.w = data->currentWhite; // TODO: currently "sweep mode" does not support white sweep
    SEGMENT.setPixelColor(i, palcol.color32);
  }
  SEGMENT.cct = data->currentCCT;
}
static const char _data_FX_MODE_SLOW_TRANSITION[] PROGMEM = "Slow Transition@Time (min),,,,,,Sweep;!;!;1;pal=2,sx=0,ix=0";

//////////////////////////////////////////////////////////////////////////////////////////
// mode data
static const char _data_RESERVED[] PROGMEM = "RSVD";

// add (or replace reserved) effect mode and data into vector
// use id==255 to find unallocated gaps (with "Reserved" data string)
// if vector size() is smaller than id (single) data is appended at the end (regardless of id)
// return the actual id used for the effect or 255 if the add failed.
uint8_t WS2812FX::addEffect(uint8_t id, mode_ptr mode_fn, const char *mode_name) {
  if (id == 255) { // find empty slot
    for (size_t i=1; i<_mode.size(); i++) if (_modeData[i] == _data_RESERVED) { id = i; break; }
  }
  if (id < _mode.size()) {
    if (_modeData[id] != _data_RESERVED) return 255; // do not overwrite an already added effect
    _mode[id]     = mode_fn;
    _modeData[id] = mode_name;
    return id;
  } else if (_mode.size() < 255) { // 255 is reserved for indicating the effect wasn't added
    _mode.push_back(mode_fn);
    _modeData.push_back(mode_name);
    if (_modeCount < _mode.size()) _modeCount++;
    return _mode.size() - 1;
  } else {
    return 255; // The vector is full so return 255
  }
}
// AI: below section was generated by an AI
/*
 * Camera map support for the custom tree effects.
 * tree_map3d.h holds the measured position of each of the 999 pixels (from four Tree Mapper videos).
 * The tree effects ask these helpers for a pixel's height and its angle around the trunk, so they draw
 * on the real tree instead of an estimated even spiral. Pixels the map does not cover (anything past
 * map pixel 999) keep the spiral estimate each effect used before.
 *
 * Angle convention (radians, 0..2pi, seen from above): 0 = right side as seen from the street,
 * pi/2 = the side facing the street (TR_FRONT), pi = left side, 3pi/2 = back of the tree.
 */
#include "tree_map3d.h"

#define TR_FRONT 1.5707963f    // angle of the street-facing side of the tree

static bool     trReady = false;
static uint16_t trAng16[TREE3D_N];   // pixel angle around the trunk, 0..65535 = 0..2pi
static uint16_t trByH[TREE3D_N];     // map indices sorted from the lowest pixel to the highest
static uint16_t trRankH[TREE3D_N];   // where each map index sits in trByH (0 = lowest pixel)
static uint16_t trYStart[257];       // first trByH position whose stored height byte is >= v

// Builds the lookup tables once: angles (so effects don't need atan2 per pixel per frame) and a
// height ordering (counting sort on the 8-bit stored height), used to find pixels near a height quickly.
static void trBuild() {
  if (trReady) return;
  uint16_t cnt[256] = {0};
  for (uint16_t k = 0; k < TREE3D_N; k++) {
    const float x = (int8_t)pgm_read_byte(&tree3d_x[k]), z = (int8_t)pgm_read_byte(&tree3d_z[k]);
    float a = atan2f(z, x); if (a < 0.0f) a += 6.2831853f;
    const uint32_t a16 = (uint32_t)(a * (65536.0f / 6.2831853f));
    trAng16[k] = a16 > 65535 ? 65535 : a16;
    cnt[pgm_read_byte(&tree3d_y[k])]++;
  }
  trYStart[0] = 0;
  for (int v = 0; v < 256; v++) trYStart[v + 1] = trYStart[v] + cnt[v];
  uint16_t fillPos[256];
  memcpy(fillPos, trYStart, sizeof(fillPos));
  for (uint16_t k = 0; k < TREE3D_N; k++) {
    const uint16_t p = fillPos[pgm_read_byte(&tree3d_y[k])]++;
    trByH[p] = k; trRankH[k] = p;
  }
  trReady = true;
}
// map index of segment pixel i, or -1 when the map doesn't cover it
static inline int trIdx(uint16_t i) { const uint32_t k = SEGMENT.start + i; return k < TREE3D_N ? (int)k : -1; }
// true when the whole segment is exactly the mapped strand (needed for height-order effects)
static inline bool trFull(uint16_t len) { return SEGMENT.start == 0 && len == TREE3D_N; }
static inline bool trSegMapped() { return SEGMENT.start < TREE3D_N; }
static inline float trMapH(int k) { return pgm_read_byte(&tree3d_y[k]) * TREE3D_Y_SCALE; }
static inline float trMapA(int k) { trBuild(); return trAng16[k] * (6.2831853f / 65536.0f); }
// outer radius of the real tree at height h (from the map), in tree heights
static float trConeR(float h) {
  if (h <= 0.05f) return tree3d_radius[0];
  if (h >= 0.95f) return tree3d_radius[9];
  const float f = (h - 0.05f) * 10.0f; const int b = (int)f; const float t = f - b;
  return tree3d_radius[b] + (tree3d_radius[b + 1] - tree3d_radius[b]) * t;
}
// segment pixel that is the n-th lowest on the real tree (n = 0 is the bottom); strand order when not mapped
static inline uint16_t trByRank(uint16_t n, uint16_t len) {
  if (!trFull(len)) return n;
  trBuild(); return trByH[n];
}
// how many pixels of the segment sit lower on the real tree than pixel i; strand order when not mapped
static inline uint16_t trRank(uint16_t i, uint16_t len) {
  if (!trFull(len)) return i;
  trBuild(); return trRankH[i];
}
// range of trByH positions [from, to) whose height lies within hLo..hHi
static inline void trHeightSpan(float hLo, float hHi, uint16_t& from, uint16_t& to) {
  trBuild();
  int lo = (int)ceilf(hLo * 255.0f), hi = (int)floorf(hHi * 255.0f);
  lo = lo < 0 ? 0 : (lo > 256 ? 256 : lo);
  hi = hi < -1 ? -1 : (hi > 255 ? 255 : hi);
  from = trYStart[lo]; to = hi < lo ? from : trYStart[hi + 1];
}
// segment pixel nearest to the spot at height h / angle a on the tree surface (distances in tree heights),
// or -1 if no mapped pixel of this segment is close
static int trNearest(float h, float a, uint16_t len) {
  int best = -1; float bestD = 1e9f;
  const float r = trConeR(h) + 0.012f;
  for (float win = 0.04f; win <= 0.33f && best < 0; win *= 2.0f) {
    uint16_t from, to; trHeightSpan(h - win, h + win, from, to);
    for (uint16_t p = from; p < to; p++) {
      const int i = (int)trByH[p] - (int)SEGMENT.start;
      if (i < 0 || i >= len) continue;
      float da = trMapA(trByH[p]) - a;
      da -= 6.2831853f * floorf(da / 6.2831853f + 0.5f);
      const float dh = trMapH(trByH[p]) - h, d = dh * dh + da * da * r * r;
      if (d < bestD) { bestD = d; best = i; }
    }
  }
  return best;
}
// AI: end

static void sbd_shuffle(uint16_t* o, uint16_t len) {
  for (uint16_t i = 0; i < len; i++) o[i] = i;
  for (uint16_t i = len - 1; i > 0; i--) {
    uint16_t j = hw_random16(i + 1);
    uint16_t t = o[i]; o[i] = o[j]; o[j] = t;
  }
}

void mode_sparkle_build_drain(void) {
  const uint16_t len = SEGLEN;
  if (!SEGENV.allocateData(len * 4)) { mode_static(); return; }
  uint8_t* heat = SEGENV.data;
  uint8_t* hue  = SEGENV.data + len;
  uint16_t* order = (uint16_t*)(SEGENV.data + len * 2);

  if (SEGENV.call == 0) {
    memset(SEGENV.data, 0, len * 2);
    SEGENV.aux0 = 0;
    SEGENV.aux1 = 0;
    SEGENV.step = 0;
  }
  if (SEGENV.call == 0 || (len > 1 && order[0] == 0 && order[len - 1] == 0)) sbd_shuffle(order, len);

  const uint8_t stepPx = 1 + (SEGMENT.speed >> 4);
  switch (SEGENV.aux1) {
    case 0:
      SEGENV.aux0 += stepPx;
      if (SEGENV.aux0 >= len) { SEGENV.aux0 = len; SEGENV.aux1 = 1; SEGENV.step = strip.now; }
      break;
    case 1:
      if (strip.now - SEGENV.step > (uint32_t)SEGMENT.custom2 * 24) SEGENV.aux1 = 2;
      break;
    case 2:
      if (SEGENV.aux0 <= stepPx) { SEGENV.aux0 = 0; SEGENV.aux1 = 3; SEGENV.step = strip.now; }
      else SEGENV.aux0 -= stepPx;
      break;
    case 3:
      if (strip.now - SEGENV.step > 1000) { SEGENV.aux1 = 0; sbd_shuffle(order, len); }
      break;
  }

  const uint16_t front = SEGENV.aux0;
  if (front > 0) {
    uint16_t count = 1 + (((uint32_t)front * (SEGMENT.intensity + 1)) >> 12);
    for (uint16_t n = 0; n < count; n++) {
      uint16_t pos = hw_random16(front);
      uint16_t idx = SEGMENT.check2 ? order[pos] : trByRank(SEGMENT.check1 ? (len - 1 - pos) : pos, len);  // bottom/top by real height
      heat[idx] = 255;
      hue[idx]  = hw_random8();
    }
  }

  const uint8_t decay = 3 + (SEGMENT.custom1 >> 4);
  for (uint16_t i = 0; i < len; i++) {
    uint8_t h = heat[i];
    if (h == 0) { SEGMENT.setPixelColor(i, BLACK); continue; }
    uint32_t base = SEGMENT.color_from_palette(hue[i], false, false, 0);
    uint32_t c = (h > 170) ? color_blend(base, WHITE, (h - 170) * 3)
                           : color_blend(BLACK, base, h + (h >> 1));
    SEGMENT.setPixelColor(i, c);
    heat[i] = (h > decay) ? h - decay : 0;
  }
}
static const char _data_FX_MODE_SPARKLE_BUILD_DRAIN[] PROGMEM = "Sparkle Build Drain@Spd,Dens,Fade spd,Hold time,,Top down,Rnd;!,!;!;1";

// AI: below section was generated by an AI
/*
 * Chase Firework Fill
 * A bright head with a fading tail launches from one end of the strip to the other.
 * When it hits the far end, a local burst flares up there and a sparkly, irregular
 * "return" region travels back toward the launch point, permanently filling pixels
 * behind it. The filled strip holds, then fades to black (optionally with sparkles),
 * and with Auto repeat it restarts in the opposite direction.
 *
 * Controls: sx = travel speed, ix = tail length, c1 = head size, c2 = return speed,
 *           c3 = hold time, o1 = start at top, o2 = sparkle fade, o3 = auto repeat.
 * Colors:   Color 1 is always used; Color 2 / Color 3 are used only when not black.
 *
 * Per-pixel data (2 bytes per pixel, allocated once per segment size):
 *   fill[i]  = index of the assigned active color (0..2), or CFF_UNFILLED
 *   spark[i] = short-lived sparkle "heat" that decays every frame (blends toward white)
 * SEGENV.aux1 = phase, SEGENV.step = phase start time,
 * SEGENV.aux0 = bit0: cycle parity (flips each repeat), bit1: current cycle starts at top,
 *               bits 8..15: per-cycle random seed for the stable jitter pattern.
 */
#define CFF_UNFILLED     255
#define CFF_PH_LAUNCH    0
#define CFF_PH_RETURN    1
#define CFF_PH_HOLD      2
#define CFF_PH_FADE      3
#define CFF_PH_PAUSE     4
#define CFF_PH_DONE      5
#define CFF_BURST_MS     350UL   // duration of the endpoint burst at the start of the return
#define CFF_FADE_MS      6000UL  // fixed fade duration, independent from return speed
#define CFF_PAUSE_MS     1000UL  // pause at black before an auto repeat

// Scale a color by level (0..255).
static uint32_t cffScale(uint32_t color, uint8_t level) {
  return RGBW32((R(color) * level) / 255, (G(color) * level) / 255, (B(color) * level) / 255, (W(color) * level) / 255);
}

// Collect the active colors: Color 1 always, Color 2 and Color 3 only when not black. Returns 1..3.
static uint8_t cffActiveColors(uint32_t colors[3]) {
  uint8_t count = 0;
  colors[count++] = SEGCOLOR(0);
  if (SEGCOLOR(1) != BLACK) colors[count++] = SEGCOLOR(1);
  if (SEGCOLOR(2) != BLACK) colors[count++] = SEGCOLOR(2);
  return count;
}

// Smooth gradient through the active colors; pos 0 = first color, 255 = last color.
static uint32_t cffGradient(const uint32_t colors[3], uint8_t count, uint8_t pos) {
  if (count == 1) return colors[0];
  if (count == 2) return color_blend(colors[0], colors[1], pos);
  return (pos < 128) ? color_blend(colors[0], colors[1], pos << 1) : color_blend(colors[1], colors[2], (pos - 128) << 1);
}

// Small integer hash, used for a stable (non-flickering) per-pixel random offset.
static uint8_t cffHash(uint16_t x, uint8_t seed) {
  uint32_t h = (uint32_t)x * 2654435761UL + (uint32_t)seed * 40503UL;
  h ^= h >> 15; h *= 2246822519UL; h ^= h >> 13;
  return (uint8_t)(h >> 8);
}

// Raise a pixel's sparkle heat without ever lowering it.
static inline void cffSpark(uint8_t* spark, uint16_t i, uint8_t heat) {
  if (spark[i] < heat) spark[i] = heat;
}

void mode_chase_firework_fill(void) {
  const uint16_t len = SEGLEN;
  if (len < 2 || !SEGENV.allocateData(len * 2)) { mode_static(); return; }
  uint8_t* fill  = SEGENV.data;        // assigned color index per pixel, or CFF_UNFILLED
  uint8_t* spark = SEGENV.data + len;  // sparkle heat per pixel

  uint32_t colors[3];
  const uint8_t numColors = cffActiveColors(colors);
  const uint32_t now = strip.now;

  // (Re)start a cycle: clear the strip state, choose the direction and a new jitter seed.
  auto startCycle = [&](bool flipParity) {
    memset(fill, CFF_UNFILLED, len);
    memset(spark, 0, len);
    uint16_t parity = (SEGENV.aux0 & 0x01) ^ (flipParity ? 1 : 0);
    const bool fromTop = SEGMENT.check1 ^ (parity != 0);
    SEGENV.aux0 = (uint16_t)(hw_random8() << 8) | (fromTop ? 0x02 : 0) | parity;
    SEGENV.aux1 = CFF_PH_LAUNCH;
    SEGENV.step = now;
  };
  if (SEGENV.call == 0) { SEGENV.aux0 = 0; startCycle(false); }

  const uint32_t elapsed = now - SEGENV.step;

  // Launch geometry. Speed: ~30 ms per pixel (sx=0) down to ~2 ms per pixel (sx=255).
  // (The suggested 90 ms/pixel low end would take 90 s on 1000 pixels, so it is tightened.)
  const uint32_t msPerPx16 = 480 - ((uint32_t)SEGMENT.speed * 448) / 255;   // ms per pixel * 16
  const uint16_t headSize  = 1 + (SEGMENT.custom1 >> 4);                    // 1..16 pixels
  const uint16_t tailLen   = 3 + ((uint32_t)SEGMENT.intensity * (len / 4)) / 255;  // 3..len/4+3 pixels
  const int32_t  endPos256 = (int32_t)(len - 1) << 8;                        // far endpoint in 1/256 px

  // Durations as requested: return 12 s .. 1.2 s, hold 0.5 s .. 16 s, fade fixed 6 s.
  const uint32_t returnDuration = 12000UL - ((uint32_t)SEGMENT.custom2 * 10800UL) / 255UL;
  const uint32_t holdDuration   = 500UL + (uint32_t)SEGMENT.custom3 * 500UL;

  // ---- phase transitions (non-blocking, time based) ----
  int32_t head256 = 0;  // launch head position (distance from the start end) in 1/256 px
  switch (SEGENV.aux1) {
    case CFF_PH_LAUNCH:
      head256 = (int32_t)(((uint64_t)elapsed * 4096) / msPerPx16);
      if (head256 >= endPos256) { head256 = endPos256; SEGENV.aux1 = CFF_PH_RETURN; SEGENV.step = now; }
      break;
    case CFF_PH_RETURN:
      if (elapsed >= returnDuration) {
        // guarantee: every pixel is filled before the hold begins
        for (uint16_t i = 0; i < len; i++) if (fill[i] == CFF_UNFILLED) { fill[i] = hw_random8(numColors); cffSpark(spark, i, 200); }
        SEGENV.aux1 = CFF_PH_HOLD; SEGENV.step = now;
      }
      break;
    case CFF_PH_HOLD:
      if (elapsed >= holdDuration) { SEGENV.aux1 = CFF_PH_FADE; SEGENV.step = now; }
      break;
    case CFF_PH_FADE:
      if (elapsed >= CFF_FADE_MS) { memset(spark, 0, len); SEGENV.aux1 = CFF_PH_PAUSE; SEGENV.step = now; }
      break;
    case CFF_PH_PAUSE:
      if (SEGMENT.check3 && elapsed >= CFF_PAUSE_MS) startCycle(true);  // auto repeat: alternate direction
      else if (!SEGMENT.check3) SEGENV.aux1 = CFF_PH_DONE;
      break;
    default:  // CFF_PH_DONE: stay black; start again if Auto repeat gets switched on
      if (SEGMENT.check3) startCycle(true);
      break;
  }
  const uint8_t phase = SEGENV.aux1;
  const uint32_t phaseTime = now - SEGENV.step;
  const bool fromTop = SEGENV.aux0 & 0x02;   // this cycle's launch starts at the top (pixel len-1)
  const uint8_t seed = SEGENV.aux0 >> 8;     // per-cycle seed for the stable jitter pattern

  // ---- render ----
  switch (phase) {
    case CFF_PH_LAUNCH: {
      // head: full brightness, slightly whitened; tail: quadratic fade while blending through the colors
      const int32_t headLen256 = (int32_t)headSize << 8;
      const int32_t tailLen256 = (int32_t)tailLen << 8;
      for (uint16_t i = 0; i < len; i++) {
        const uint16_t r = trRank(i, len);                    // height order on the real tree (strand order if not mapped)
        const uint16_t d = fromTop ? (len - 1 - r) : r;      // distance from the launch end
        const int32_t behind = head256 - ((int32_t)d << 8);  // how far this pixel is behind the head front
        uint32_t c = BLACK;
        if (behind < 0) {
          if (behind > -256) c = cffScale(color_blend(colors[0], WHITE, 96), 256 + behind);  // anti-aliased leading edge
        } else if (behind < headLen256) {
          c = color_blend(colors[0], WHITE, 96);
        } else if (behind < headLen256 + tailLen256) {
          const uint8_t t = ((behind - headLen256) * 255) / tailLen256;  // 0 at head, 255 at tail end
          const uint8_t level = ((255 - t) * (255 - t)) / 255;
          c = cffScale(cffGradient(colors, numColors, t), level);
        }
        SEGMENT.setPixelColor(i, c);
      }
      return;
    }

    case CFF_PH_RETURN: {
      const bool impactAtTop = !fromTop;  // the head ended at the opposite end
      const uint32_t progress = (phaseTime >= returnDuration) ? 65535UL : (phaseTime * 65535UL) / returnDuration;
      const int32_t returnPos = (int32_t)((progress * (len - 1)) / 65535UL);  // distance from impact that is "done"
      const int32_t jitterRange = max<int32_t>(4, len / 8);
      const int32_t activeBand  = max<int32_t>(8, len / 5);
      const uint8_t burstFade   = (phaseTime < CFF_BURST_MS) ? 255 - (phaseTime * 255) / CFF_BURST_MS : 0;
      const int32_t burstRadius = max<int32_t>(6, len / 12);

      for (uint16_t i = 0; i < len; i++) {
        const uint16_t r = trRank(i, len);                      // height order on the real tree
        const int32_t dist = impactAtTop ? (len - 1 - r) : r;  // distance from the impact point
        // Stable irregular activation point: a coarse "cluster" offset (groups of ~6 pixels)
        // plus a fine per-pixel offset, so pixels light in scattered clumps, some early, some late.
        const int32_t coarse = (int32_t)cffHash(dist / 6, seed) - 128;
        const int32_t fine   = (int32_t)cffHash(dist + 1000, seed ^ 0x5A) - 128;
        const int32_t jitter = ((coarse * 3 + fine) * jitterRange) / 512;
        const int32_t activationPoint = constrain(dist + jitter, (int32_t)0, (int32_t)len - 1);

        if (activationPoint <= returnPos) {
          // behind the return front: fill permanently with a random active color, flash on arrival
          if (fill[i] == CFF_UNFILLED) { fill[i] = hw_random8(numColors); cffSpark(spark, i, 255); }
          else if (hw_random8() < 3) cffSpark(spark, i, 140);  // occasional twinkle in the filled area
        } else if (activationPoint <= returnPos + activeBand) {
          // inside the active band ahead of the front: random sparks, more likely near the front
          const uint8_t ahead = ((activationPoint - returnPos) * 255) / activeBand;  // 0 near front .. 255 far
          const uint8_t chance = ((255 - ahead) * (255 - ahead)) >> 11;            // up to ~31/256 per frame
          if (hw_random8() < chance) cffSpark(spark, i, 160 + hw_random8(96));
        }

        // endpoint burst: a short local flare growing outward from the impact point
        if (burstFade && dist < burstRadius) {
          const int32_t reach = burstRadius - (burstRadius * burstFade) / 400;  // grows from ~40% to full radius
          if (dist <= reach) cffSpark(spark, i, (burstFade * (reach - dist + 1)) / (reach + 1));
        }

        uint32_t c = BLACK;
        // unfilled sparks use a stable per-pixel color so they don't flicker between colors
        const uint8_t ci = (fill[i] == CFF_UNFILLED) ? (cffHash(i, seed ^ 0xA5) % numColors) : (fill[i] % numColors);
        const uint32_t base = colors[ci];
        if (fill[i] != CFF_UNFILLED) c = base;
        if (spark[i]) {
          // sparkle: brighten toward white; unfilled pixels flash and fall back to black
          const uint32_t hot = color_blend(base, WHITE, spark[i] >> 1);
          c = (fill[i] == CFF_UNFILLED) ? cffScale(hot, spark[i]) : color_blend(base, hot, spark[i]);
        }
        // the launch tail lingers briefly at the impact end and fades out
        if (burstFade && fill[i] == CFF_UNFILLED) {
          const int32_t behind = endPos256 - ((int32_t)(fromTop ? (len - 1 - r) : r) << 8);
          const int32_t tailSpan = (int32_t)(headSize + tailLen) << 8;
          if (behind >= 0 && behind < tailSpan) {
            const uint8_t t = (behind * 255) / tailSpan;
            const uint8_t level = (((255 - t) * (255 - t)) / 255 * burstFade) / 255;
            uint32_t tc = cffScale(cffGradient(colors, numColors, t), level);
            c = color_add(c, tc);
          }
        }
        SEGMENT.setPixelColor(i, c);
        spark[i] = (spark[i] > 10) ? spark[i] - 10 : 0;
      }
      return;
    }

    case CFF_PH_HOLD:
    case CFF_PH_FADE: {
      // Hold: full strand with very sparse twinkles.
      // Fade with "Sparkle fade" on: every pixel goes out on its own at a random moment within the fade,
      //   flashing white-hot and then cooling to black, so the strand empties out randomly.
      // Fade with "Sparkle fade" off: the whole strand eases out smoothly together.
      const bool fading = (phase == CFF_PH_FADE);
      const bool sparkleOut = fading && SEGMENT.check2;
      const uint32_t pxOutMs = 700;                          // how long one pixel takes to flash and go dark
      const uint32_t window  = CFF_FADE_MS - pxOutMs;        // pixels start going out anywhere in this window
      uint16_t level16 = 65535;                              // smooth whole-strand level (sparkle fade off)
      if (fading && !sparkleOut) {
        const uint32_t t = (phaseTime >= CFF_FADE_MS) ? 65535UL : (phaseTime * 65535UL) / CFF_FADE_MS;
        level16 = (uint16_t)(((65535UL - t) * (65535UL - t)) >> 16);
      }

      // a few gentle twinkles on pixels that are still lit
      if (!fading || sparkleOut) {
        if (hw_random8() < 64) for (uint16_t n = 0; n < 1 + len / 400; n++) cffSpark(spark, hw_random16(len), 90);
      }

      for (uint16_t i = 0; i < len; i++) {
        const uint32_t base = (fill[i] == CFF_UNFILLED) ? colors[0] : colors[fill[i] % numColors];
        uint32_t c;
        if (sparkleOut) {
          // stable random moment for this pixel (16-bit, so pixels don't go out in clumps)
          const uint32_t r16 = ((uint32_t)cffHash(i + 3000, seed ^ 0x3C) << 8) | cffHash(i + 7000, seed ^ 0xC3);
          const uint32_t outAt = (r16 * window) >> 16;
          if (phaseTime < outAt) {
            c = base;
            if (spark[i]) c = color_blend(base, WHITE, spark[i] >> 1);
          } else {
            const uint32_t dt = phaseTime - outAt;
            if (dt >= pxOutMs) c = BLACK;
            else {
              const uint32_t u = (dt * 255) / pxOutMs;                // 0..255 through this pixel's exit
              const uint8_t heat = ((255 - u) * (255 - u)) / 255;      // white-hot that cools quickly
              const uint8_t lvl  = (u < 25) ? 255 : heat;              // brief full-bright pop, then dims
              c = cffScale(color_blend(base, WHITE, (heat * 3) >> 2), lvl);
            }
          }
        } else {
          c = (level16 == 65535) ? base
              : RGBW32((R(base) * (uint32_t)level16) >> 16, (G(base) * (uint32_t)level16) >> 16,
                       (B(base) * (uint32_t)level16) >> 16, (W(base) * (uint32_t)level16) >> 16);
          if (!fading && spark[i]) c = color_blend(base, WHITE, spark[i] >> 1);
        }
        SEGMENT.setPixelColor(i, c);
        spark[i] = (spark[i] > 12) ? spark[i] - 12 : 0;
      }
      return;
    }

    default:  // pause / done: black
      SEGMENT.fill(BLACK);
      return;
  }
}
static const char _data_FX_MODE_CHASE_FIREWORK_FILL[] PROGMEM = "Chase Firework Fill@Travel spd,Tail len,Head size,Return spd,Hold time,Start at top,Sprk fade,Auto rpt;C1,C2,C3;;1;c1=48,c3=8,o2=1,o3=1";
// AI: end

// AI: below section was generated by an AI
/*
 * Halloween effects for a strand wrapped in an even spiral around a cone-shaped tree.
 *
 * Shared geometry: pixel 0 is the bottom, the last pixel is the top. With even vertical spacing
 * between wraps, the wire length up to height h on a cone is proportional to 1-(1-h)^2, so
 * pixel fraction f maps to height h = 1 - sqrt(1 - f), and the angle around the trunk is
 * 2*pi*wraps*h. "Tree wraps" (c3) is how many times the strand goes around the tree; with it the
 * effects can place things at a height and an angle (straight up/down on the real tree) instead of
 * only along the wire. These effects were previewed in a browser visualizer using the same math.
 */
#define HW_TAU   6.2831853f
#define HW_RAD   0.42f    // cone base radius relative to tree height (only affects horizontal sizes)

static inline float hwRand() { return hw_random16() * (1.0f / 65536.0f); }
static inline float hwClamp01(float x) { return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x); }
static inline float hwSmooth(float x) { x = hwClamp01(x); return x * x * (3.0f - 2.0f * x); }
// cheap approximation of exp(-d2) for d2 >= 0 (enough for soft light spots)
static inline float hwGauss(float d2) { return d2 > 6.0f ? 0.0f : 1.0f / (1.0f + d2 + 0.5f * d2 * d2 + 0.1667f * d2 * d2 * d2); }
// height (0 = bottom, 1 = top) of pixel i
static inline float hwHeight(uint16_t i, uint16_t len) {
  const int k = trIdx(i);
  if (k >= 0) return trMapH(k);                                                   // measured height (camera map)
  const float f = (len > 1) ? (float)i / (float)(len - 1) : 0.0f; return 1.0f - sqrtf(1.0f - f);  // even-spiral estimate
}
// angle around the trunk of pixel i at height h: measured from the map, or the even-spiral estimate 2*pi*wraps*h
static inline float hwPixAng(uint16_t i, float h, float N) { const int k = trIdx(i); return k >= 0 ? trMapA(k) : HW_TAU * N * h; }
// same as hwPixAng, as a fraction of a turn 0..1
static inline float hwPixAz(uint16_t i, float h, float N) { const int k = trIdx(i); return k >= 0 ? trMapA(k) * (1.0f / HW_TAU) : (N * h - floorf(N * h)); }
// radius of the tree at height h: the real outline when mapped, else the assumed cone
static inline float trRad(float h) { return trSegMapped() ? trConeR(h) + 0.012f : HW_RAD * (1.0f - h) + 0.012f; }
// angle of the street-facing side (faces and fronts are drawn there)
static inline float trFront() { return trSegMapped() ? TR_FRONT : 0.0f; }
// (fractional) pixel index at height h
static inline float hwIndexAt(float h, uint16_t len) { h = hwClamp01(h); return (1.0f - (1.0f - h) * (1.0f - h)) * (float)(len - 1); }
// signed angle difference a-b wrapped to -pi..pi
static inline float hwAngDiff(float a, float b) { const float d = a - b; return d - HW_TAU * floorf(d / HW_TAU + 0.5f); }
// horizontal distance on the tree surface (in tree heights) between pixel i (at height h) and angle ac
static inline float hwArc(uint16_t i, float h, float N, float ac) { return fabsf(hwAngDiff(hwPixAng(i, h, N), ac)) * trRad(h); }
// scale a color by a float factor, saturating at 255
static uint32_t hwColor(uint32_t c, float k) {
  if (k <= 0.0f) return BLACK;
  const float r = R(c) * k, g = G(c) * k, b = B(c) * k, w = W(c) * k;
  return RGBW32(r > 255.0f ? 255 : (uint8_t)r, g > 255.0f ? 255 : (uint8_t)g, b > 255.0f ? 255 : (uint8_t)b, w > 255.0f ? 255 : (uint8_t)w);
}
static uint32_t hwMix(uint32_t a, uint32_t b, float t) { return color_blend(a, b, (uint8_t)(hwClamp01(t) * 255.0f)); }
// stable integer hash -> 0..1
static inline float hwHash2(int32_t i, int32_t j) {
  uint32_t x = (uint32_t)i * 374761393U + (uint32_t)j * 668265263U;
  x = (x * 0x27d4eb2dU) ^ 0x165667b1U;
  x ^= x >> 15; x *= 0x85ebca6bU; x ^= x >> 13; x *= 0xc2b2ae35U; x ^= x >> 16;
  return x * (1.0f / 4294967296.0f);
}
// smooth 2D value noise, 0..1
static float hwNoise(float x, float y) {
  const float xf0 = floorf(x), yf0 = floorf(y);
  const int32_t xi = (int32_t)xf0, yi = (int32_t)yf0;
  const float xf = x - xf0, yf = y - yf0;
  const float u = xf * xf * (3.0f - 2.0f * xf), v = yf * yf * (3.0f - 2.0f * yf);
  const float a = hwHash2(xi, yi), b = hwHash2(xi + 1, yi), c = hwHash2(xi, yi + 1), d = hwHash2(xi + 1, yi + 1);
  return a + (b - a) * u + (c - a) * v + (a - b - c + d) * u * v;
}
// add a soft spot of light centered at height hc / angle ac; hr = vertical radius, pr = horizontal radius
static void hwBlob(uint16_t len, float N, float hc, float ac, float hr, float pr, uint32_t col, float k) {
  if (k <= 0.0f || len < 2) return;
  if (trSegMapped()) {  // mapped tree: visit only the pixels whose real height is near the spot
    uint16_t from, to; trHeightSpan(hc - 2.2f * hr, hc + 2.2f * hr, from, to);
    for (uint16_t p = from; p < to; p++) {
      const int i = (int)trByH[p] - (int)SEGMENT.start;
      if (i < 0 || i >= len) continue;
      const float h = trMapH(trByH[p]);
      const float da = fabsf(hwAngDiff(trMapA(trByH[p]), ac)) * trRad(h) / pr;
      if (da > 2.4f) continue;
      const float dh = (h - hc) / hr;
      const float v = hwGauss(dh * dh + da * da) * k;
      if (v > 0.004f) SEGMENT.addPixelColor(i, hwColor(col, v));
    }
    return;
  }
  int lo = (int)hwIndexAt(hc - 2.2f * hr, len);
  int hi = (int)ceilf(hwIndexAt(hc + 2.2f * hr, len));
  if (hi > len - 1) hi = len - 1;
  for (int i = lo; i <= hi; i++) {
    const float h = hwHeight(i, len);
    const float da = hwArc(i, h, N, ac) / pr;
    if (da > 2.4f) continue;
    const float dh = (h - hc) / hr;
    const float v = hwGauss(dh * dh + da * da) * k;
    if (v > 0.004f) SEGMENT.addPixelColor(i, hwColor(col, v));
  }
}
// common per-frame timing: seconds since last frame (capped) and a slowly running clock in seconds
static inline float hwFrame(uint32_t& last, float& tt) {
  const uint32_t now = strip.now;
  uint32_t d = now - last; if (d > 60) d = 60;
  last = now;
  const float dts = d * 0.001f;
  tt += dts; if (tt > 3600.0f) tt -= 3600.0f;  // keep float precision; a jump once an hour is invisible in noise
  return dts;
}
static inline float hwWraps() { return (float)max((int)SEGMENT.custom3, 4); }

/*
 * Halloween Cauldron Boil: a churning brew in the bottom of the tree, bubbles that rise and pop into sparks,
 * vapor wisps above, and occasional boil-overs that surge up the tree and settle back.
 */
struct HwBubble { float h, a, v, s; };
struct HwSpark  { float h, a, v, va, life; };
struct HwCauldron {
  uint32_t last, next, surgeT;
  float tt, ph, acc;
  uint8_t nb, ns;
  HwBubble b[40];
  HwSpark s[60];
};

void mode_halloween_cauldron(void) {
  const uint16_t len = SEGLEN;
  if (len < 2 || !SEGENV.allocateData(sizeof(HwCauldron))) { mode_static(); return; }
  HwCauldron* st = reinterpret_cast<HwCauldron*>(SEGENV.data);
  const uint32_t now = strip.now;
  if (SEGENV.call == 0) { memset(st, 0, sizeof(HwCauldron)); st->last = now; st->next = now + 5000; st->surgeT = now - 100000; }
  const float dts = hwFrame(st->last, st->tt);
  const float N = hwWraps();
  const uint32_t brew = SEGCOLOR(0), spark = SEGCOLOR(1), vapor = SEGCOLOR(2);

  const float spd = 0.35f + SEGMENT.speed / 255.0f * 1.65f;
  const float level = 0.10f + SEGMENT.intensity / 255.0f * 0.45f;
  st->ph += dts * spd; if (st->ph > 1000.0f) st->ph -= 1000.0f;
  if (SEGMENT.check1 && (int32_t)(now - st->next) >= 0) {
    st->surgeT = now;
    st->next = now + (uint32_t)((22000.0f - SEGMENT.custom2 / 255.0f * 18000.0f) * (0.6f + hwRand() * 0.8f));
  }
  const float ss = (int32_t)(now - st->surgeT) * 0.001f;
  const float surge = (ss >= 0.0f && ss < 3.2f) ? (ss < 0.9f ? hwSmooth(ss / 0.9f) : 1.0f - hwSmooth((ss - 0.9f) / 2.3f)) : 0.0f;
  const float surf = level + surge * (0.92f - level);

  // brew below the surface, vapor wisps above
  for (int i = 0; i < len; i++) {
    const float h = hwHeight(i, len), a = hwPixAng(i, h, N);
    const float ca = cos_approx(a), sa = sin_approx(a);
    uint32_t c = BLACK;
    if (h < surf) {
      const float n = hwNoise(ca * 1.3f + st->ph * 0.6f, h * 9.0f - st->ph * 1.2f + sa * 1.3f);
      const float foam = max(0.0f, 1.0f - (surf - h) / 0.05f);
      const float b = (0.22f + 0.6f * n + foam * 0.5f) * (0.7f + 0.3f * h / surf);
      c = hwColor(hwMix(brew, WHITE, foam * 0.35f), b);
    } else {
      const float fall = 1.0f - (h - surf) / 0.45f;
      if (fall > 0.0f) {
        const float v = hwNoise(ca * 2.0f + st->ph * 0.3f, h * 4.0f - st->ph * 0.8f + sa * 2.0f);
        c = hwColor(vapor, max(0.0f, v - 0.5f) * 2.0f * fall * 0.45f);
      }
    }
    SEGMENT.setPixelColor(i, c);
  }

  // spawn bubbles (more during a boil-over)
  st->acc += (2.0f + SEGMENT.custom1 / 255.0f * 38.0f) * (0.4f + surge) * dts;
  while (st->acc >= 1.0f && st->nb < 40) {
    st->acc -= 1.0f;
    HwBubble& b = st->b[st->nb++];
    b.h = hwRand() * surf * 0.9f; b.a = hwRand() * HW_TAU; b.v = (0.05f + hwRand() * 0.09f) * spd; b.s = 0.7f + hwRand() * 0.6f;
  }
  if (st->acc > 1.0f) st->acc = 1.0f;

  const uint32_t bubbleCol = hwMix(brew, WHITE, 0.55f);
  const float minHr = 0.55f / N;
  for (int k = 0; k < st->nb; ) {
    HwBubble& b = st->b[k];
    b.h += b.v * dts; b.v *= 1.0f + dts * 0.7f;
    if (b.h >= surf) {
      // pop: release a few sparks
      if (SEGMENT.check2) {
        for (int n = 2 + hw_random8(3); n > 0 && st->ns < 60; n--) {
          HwSpark& p = st->s[st->ns++];
          p.h = surf; p.a = b.a + (hwRand() - 0.5f) * 0.4f; p.v = (0.12f + hwRand() * 0.25f) * spd;
          p.va = (hwRand() - 0.5f) * 1.2f; p.life = 0.6f + hwRand() * 0.9f;
        }
      }
      st->b[k] = st->b[--st->nb];  // remove (swap with last)
      continue;
    }
    hwBlob(len, N, b.h, b.a, minHr * b.s, 0.028f * b.s, bubbleCol, 0.9f);
    k++;
  }
  for (int k = 0; k < st->ns; ) {
    HwSpark& p = st->s[k];
    p.h += p.v * dts; p.v *= 1.0f - dts * 0.6f; p.a += p.va * dts; p.life -= dts;
    if (p.life <= 0.0f || p.h > 1.0f) { st->s[k] = st->s[--st->ns]; continue; }
    hwBlob(len, N, p.h, p.a, minHr * 0.9f, 0.02f, spark, min(1.0f, p.life / 0.8f) * 1.1f);
    k++;
  }
}
static const char _data_FX_MODE_HALLOWEEN_CAULDRON[] PROGMEM = "Halloween Cauldron Boil@Spd,Brew level,Bubbles,Boil-over rate,Wraps,Boil-over,Sparks;Brew,Sparks,Vapor;;1;sx=120,ix=110,c1=140,c2=120,c3=12,o1=1,o2=1,k0=4DFF2E,k1=B04DFF,k2=2EC4A0";

/*
 * Halloween Ghost Orbit: translucent ghosts circle the tree, bobbing, with wispy trails, over a cold haze.
 */
struct HwGhost { float a, ph, ph2, k, seed; };
struct HwGhosts { uint32_t last; float tt; HwGhost g[8]; };

void mode_halloween_ghosts(void) {
  const uint16_t len = SEGLEN;
  if (len < 2 || !SEGENV.allocateData(sizeof(HwGhosts))) { mode_static(); return; }
  HwGhosts* st = reinterpret_cast<HwGhosts*>(SEGENV.data);
  if (SEGENV.call == 0) {
    memset(st, 0, sizeof(HwGhosts)); st->last = strip.now;
    for (int k = 0; k < 8; k++) { st->g[k].a = hwRand() * HW_TAU; st->g[k].ph = hwRand() * HW_TAU; st->g[k].ph2 = hwRand() * HW_TAU; st->g[k].k = 0.7f + hwRand() * 0.6f; st->g[k].seed = k * 7.3f; }
  }
  const float dts = hwFrame(st->last, st->tt), tt = st->tt;
  const float N = hwWraps();
  const uint32_t ghost = SEGCOLOR(0), trail = SEGCOLOR(1), haze = SEGCOLOR(2);

  const float hz = SEGMENT.custom2 / 255.0f;
  for (int i = 0; i < len; i++) {
    const float h = hwHeight(i, len), a = hwPixAng(i, h, N);
    const float n = hwNoise(cos_approx(a) * 1.4f + tt * 0.08f, h * 5.0f + sin_approx(a) * 1.4f - tt * 0.05f);
    SEGMENT.setPixelColor(i, hwColor(haze, hz * (0.12f + 0.88f * n * n) * 0.8f));
  }
  const int count = 1 + (SEGMENT.intensity * 7 + 127) / 255;
  const float dir = SEGMENT.check1 ? -1.0f : 1.0f, w = 0.15f + SEGMENT.speed / 255.0f * 1.4f;
  const float hr = max(0.6f / N, 0.035f + SEGMENT.custom1 / 255.0f * 0.08f), pr = 0.04f + SEGMENT.custom1 / 255.0f * 0.11f;
  for (int g = 0; g < count; g++) {
    HwGhost& G = st->g[g];
    G.a += dir * w * G.k * dts; if (G.a > 1000.0f || G.a < -1000.0f) G.a = fmodf(G.a, HW_TAU);
    const float hc = 0.16f + 0.66f * hwNoise(G.seed, tt * 0.04f * G.k) + 0.05f * sin_approx(tt * 1.1f * G.k + G.ph);
    const float vis = SEGMENT.check2 ? hwSmooth((sin_approx(tt * 0.35f * G.k + G.ph2) + 0.3f) * 1.6f) : 1.0f;
    if (vis <= 0.01f) continue;
    const float step = pr * 0.85f / (HW_RAD * (1.0f - hc) + 0.03f);
    for (int s = 4; s >= 0; s--) {  // trail first, head last
      const float k = vis * (s == 0 ? 1.0f : 0.5f * powf(1.0f - s / 5.0f, 1.5f));
      const uint32_t c = (s == 0) ? ghost : hwMix(ghost, trail, min(1.0f, s / 2.5f));
      hwBlob(len, N, hc + s * 0.008f, G.a - dir * s * step, hr * (1.0f - s * 0.08f), pr * (1.0f - s * 0.12f), c, k);
    }
  }
}
static const char _data_FX_MODE_HALLOWEEN_GHOSTS[] PROGMEM = "Halloween Ghost Orbit@Orbit spd,Ghosts,Ghost size,Haze,Wraps,Rev orbit,Vanish;Ghost,Trail,Haze;;1;sx=90,ix=110,c1=120,c2=90,c3=12,o2=1,k0=DFF6FF,k1=5FB8FF,k2=12245A";

/*
 * Halloween Haunted Eyes: pairs of glowing eyes open in the dark, blink, glance sideways and close.
 * Jump scare: every 18-34 s all eyes snap open together.
 */
struct HwEye { uint32_t t0, dur, nextBlink, blinkT, until; uint16_t pos; uint8_t state, col; };
struct HwEyes { uint32_t nextScare, scareT; HwEye e[24]; };

// random time until the next blink, shorter with a higher Blink rate
static uint32_t hwBlinkGap() {
  const uint32_t base = 4200 - (uint32_t)SEGMENT.speed * 3400 / 255;
  return (uint32_t)(base * (0.5f + hwRand()));
}
// open an eye pair at a free spot that doesn't crowd another open pair; leaves it closed if none is found
static void hwOpenEye(HwEyes* st, int idx, int count, int gap, uint16_t len, uint8_t numColors, uint32_t now, uint32_t dur) {
  for (int tries = 0; tries < 25; tries++) {
    const int p = 1 + (int)hw_random16(len - gap - 3);
    bool ok = true;
    for (int k = 0; k < count && ok; k++) {
      const int dist = (int)st->e[k].pos - p;
      if (st->e[k].state && dist <= gap + 5 && dist >= -(gap + 5)) ok = false;
    }
    if (!ok) continue;
    HwEye& eye = st->e[idx];
    eye.state = 1; eye.pos = p; eye.t0 = now; eye.dur = dur;
    eye.nextBlink = now + hwBlinkGap(); eye.blinkT = now - 10000; eye.col = hw_random8(numColors);
    return;
  }
}

void mode_halloween_haunted_eyes(void) {
  const uint16_t len = SEGLEN;
  if (len < 12 || !SEGENV.allocateData(sizeof(HwEyes))) { mode_static(); return; }
  HwEyes* st = reinterpret_cast<HwEyes*>(SEGENV.data);
  const uint32_t now = strip.now;
  if (SEGENV.call == 0) {
    memset(st, 0, sizeof(HwEyes));
    st->nextScare = now + 14000; st->scareT = now - 100000;
    for (int k = 0; k < 24; k++) st->e[k].until = now + hw_random16(4000);
  }
  uint32_t colors[3];
  uint8_t numColors = 0;
  colors[numColors++] = SEGCOLOR(0);
  if (SEGCOLOR(1) != BLACK) colors[numColors++] = SEGCOLOR(1);
  if (SEGCOLOR(2) != BLACK) colors[numColors++] = SEGCOLOR(2);

  const int count = 2 + (SEGMENT.intensity * 22 + 127) / 255;
  const int gap = 1 + (SEGMENT.custom1 * 3 + 127) / 255;
  const int maxPos = len - gap - 3;

  // jump scare: every closed pair opens at once, open ones stay open through it
  if (SEGMENT.check1 && (int32_t)(now - st->nextScare) >= 0) {
    st->scareT = now; st->nextScare = now + 18000 + hw_random16(16000);
    for (int k = 0; k < count; k++) {
      if (!st->e[k].state) hwOpenEye(st, k, count, gap, len, numColors, now, 1500);
      else if (st->e[k].dur < now - st->e[k].t0 + 1500) st->e[k].dur = now - st->e[k].t0 + 1500;
    }
  }
  const bool scaring = (now - st->scareT) < 1400;

  SEGMENT.fill(BLACK);
  for (int k = 0; k < count; k++) {
    HwEye& eye = st->e[k];
    if (!eye.state) {
      if ((int32_t)(now - eye.until) >= 0 && !scaring)
        hwOpenEye(st, k, count, gap, len, numColors, now, (uint32_t)((1500.0f + SEGMENT.custom2 / 255.0f * 7000.0f) * (0.6f + hwRand() * 0.8f)));
      continue;
    }
    if ((int)eye.pos > maxPos) eye.pos = maxPos;  // segment got shorter or spacing grew
    const uint32_t age = now - eye.t0;
    if (age >= eye.dur + 300) { eye.state = 0; eye.until = now + 800 + hw_random16(5000); continue; }
    const float opening = age < 350 ? age / 350.0f : 1.0f;
    const uint32_t left = eye.dur + 300 - age;
    const float closing = left < 300 ? left / 300.0f : 1.0f;
    float lid = opening * closing;
    if ((int32_t)(now - eye.nextBlink) >= 0 && !scaring) {
      eye.blinkT = now;
      eye.nextBlink = now + ((hw_random8() < 64) ? 260U : hwBlinkGap());  // sometimes a double blink
      if (hw_random8() < 77) {  // glance one pixel sideways
        int p = (int)eye.pos + ((hw_random8() < 128) ? -1 : 1);
        if (p < 1) p = 1;
        if (p > maxPos) p = maxPos;
        eye.pos = p;
      }
    }
    const uint32_t db = now - eye.blinkT;
    if (db < 180) {
      if (db < 70) lid *= 1.0f - db / 70.0f;
      else if (db < 110) lid = 0.0f;
      else lid *= (db - 110) / 70.0f;
    }
    if (scaring) lid = 1.0f;
    const float bright = lid * (0.85f + 0.15f * sin_approx((float)(now % 100000U) * 0.003f + eye.pos)) * (scaring ? 1.15f : 1.0f);
    const uint32_t c = colors[eye.col % numColors];
    const int p0 = eye.pos;
    int p1 = eye.pos + gap + 1;
    bool sideBySide = false;
    if (trSegMapped()) {  // mapped tree: pick the pixel level with the first eye, a little to the side
      const float h = hwHeight(p0, len);
      const int m = trNearest(h, hwPixAng(p0, h, 0.0f) + (0.03f + 0.015f * gap) / trRad(h), len);
      if (m >= 0 && m != p0) { p1 = m; sideBySide = true; }
    }
    SEGMENT.addPixelColor(p0, hwColor(c, bright));
    SEGMENT.addPixelColor(p1, hwColor(c, bright));
    if (SEGMENT.check2) {  // soft glow around (and, along the strand, between) the eyes
      SEGMENT.addPixelColor(p0 - 1, hwColor(c, bright * 0.12f));
      if (p1 + 1 < len) SEGMENT.addPixelColor(p1 + 1, hwColor(c, bright * 0.12f));
      if (!sideBySide) for (int q = p0 + 1; q < p1; q++) SEGMENT.addPixelColor(q, hwColor(c, bright * 0.05f));
    }
  }
}
static const char _data_FX_MODE_HALLOWEEN_HAUNTED_EYES[] PROGMEM = "Halloween Haunted Eyes@Blink rate,Eyes,Eye space,Stare time,,Jump scare,Glow;Eyes 1,Eyes 2,Eyes 3;;1;sx=110,ix=120,c1=60,c2=130,o1=1,o2=1,k0=FFB000,k1=FF1A00,k2=7CFF00";

/*
 * Halloween Spider Drop: red-eyed spiders drop from the top on silk, dangle (and wiggle), then climb back.
 * Dew drops in the web catch the light at random.
 */
struct HwSpider { float a, h, target; uint32_t until; uint8_t state; };  // state 0 rest, 1 drop, 2 dangle, 3 climb
struct HwSpiders { uint32_t last; float tt, acc; HwSpider s[6]; };

void mode_halloween_spiders(void) {
  const uint16_t len = SEGLEN;
  if (len < 2 || !SEGENV.allocateData(sizeof(HwSpiders) + len)) { mode_static(); return; }
  HwSpiders* st = reinterpret_cast<HwSpiders*>(SEGENV.data);
  uint8_t* heat = SEGENV.data + sizeof(HwSpiders);  // dew glint brightness per pixel
  const uint32_t now = strip.now;
  if (SEGENV.call == 0) {
    memset(SEGENV.data, 0, sizeof(HwSpiders) + len); st->last = now;
    for (int k = 0; k < 6; k++) st->s[k].until = now + hw_random16(2500);
  }
  const float dts = hwFrame(st->last, st->tt), tt = st->tt;
  const float N = hwWraps();
  const uint32_t eye = SEGCOLOR(0), silk = SEGCOLOR(1), dew = SEGCOLOR(2);

  SEGMENT.fill(BLACK);
  st->acc += SEGMENT.custom2 / 255.0f * 30.0f * dts;
  while (st->acc >= 1.0f) { st->acc -= 1.0f; heat[hw_random16(len)] = 255; }
  const uint8_t cool = (uint8_t)min(255.0f, dts * 2.5f * 255.0f + 1.0f);
  for (int i = 0; i < len; i++) {
    if (!heat[i]) continue;
    const float hv = heat[i] / 255.0f;
    SEGMENT.setPixelColor(i, hwColor(dew, hv * hv * 0.8f));
    heat[i] = heat[i] > cool ? heat[i] - cool : 0;
  }

  const int count = 1 + (SEGMENT.intensity * 5 + 127) / 255;
  const float depth = 0.15f + SEGMENT.custom1 / 255.0f * 0.8f, vd = 0.1f + SEGMENT.speed / 255.0f * 0.45f;
  for (int n = 0; n < count; n++) {
    HwSpider& sp = st->s[n];
    if (sp.state == 0) {
      if ((int32_t)(now - sp.until) < 0) continue;
      sp.state = 1; sp.a = hwRand() * HW_TAU; sp.h = 1.02f; sp.target = 1.0f - depth * (0.7f + hwRand() * 0.3f);
    }
    if (sp.state == 1) { sp.h -= vd * dts; if (sp.h <= sp.target) { sp.h = sp.target; sp.state = 2; sp.until = now + 1500 + hw_random16(3000); } }
    else if (sp.state == 2) { if ((int32_t)(now - sp.until) >= 0) sp.state = 3; }
    else if (sp.state == 3) { sp.h += vd * 0.45f * dts; if (sp.h >= 1.02f) { sp.state = 0; sp.until = now + 800 + hw_random16(3000); continue; } }
    const float hs = sp.h + ((sp.state == 2 && SEGMENT.check1) ? 0.4f / N * sin_approx(tt * 12.0f + n) : 0.0f);
    // silk thread straight up from the spider to the top of the tree, with a glint running down it
    for (int i = trSegMapped() ? 0 : (int)hwIndexAt(hs, len); i < len; i++) {
      const float h = hwHeight(i, len);
      if (h < hs) continue;
      const float d = hwArc(i, h, N, sp.a) / 0.016f;
      if (d > 2.0f) continue;
      const float v = hwGauss(d * d);
      const float gl = 0.5f + 0.5f * sin_approx(h * 40.0f - tt * 6.0f);
      SEGMENT.addPixelColor(i, hwColor(silk, v * (0.16f + 0.3f * gl * gl * gl * gl * gl * gl)));
    }
    hwBlob(len, N, hs, sp.a, 0.55f / N * 1.3f, 0.07f, eye, 0.22f);  // faint legs
    hwBlob(len, N, hs, sp.a, 0.55f / N, 0.026f, eye, 1.15f);        // glowing eyes
  }
}
static const char _data_FX_MODE_HALLOWEEN_SPIDERS[] PROGMEM = "Halloween Spider Drop@Drop spd,Spiders,Drop depth,Dew glints,Wraps,Wiggle;Eyes,Silk,Dew;;1;sx=110,ix=90,c1=150,c2=90,c3=12,o1=1,k0=FF2200,k1=C8D0FF,k2=5EF0FF";

/*
 * Halloween Possessed Heartbeat: a lub-dub heartbeat pulses the tree, each beat sends a shockwave up
 * (or down) the tree and lights red veins. Panic: the heart races, flatlines, then jolts back.
 */
struct HwHeart { uint32_t last; float tt, ph, beatT, cycle; uint8_t nw; float waves[8]; };

void mode_halloween_heart(void) {
  const uint16_t len = SEGLEN;
  if (len < 2 || !SEGENV.allocateData(sizeof(HwHeart))) { mode_static(); return; }
  HwHeart* st = reinterpret_cast<HwHeart*>(SEGENV.data);
  if (SEGENV.call == 0) { memset(st, 0, sizeof(HwHeart)); st->last = strip.now; st->beatT = -100.0f; }
  // own clock (not wrapped by hwFrame) because beat and wave times are stored relative to it
  uint32_t d = strip.now - st->last; if (d > 60) d = 60; st->last = strip.now;
  const float dts = d * 0.001f;
  st->tt += dts;
  if (st->tt > 20000.0f) {  // shift all stored times to keep float precision
    st->tt -= 20000.0f; st->beatT -= 20000.0f; st->cycle -= 20000.0f;
    for (int k = 0; k < st->nw; k++) st->waves[k] -= 20000.0f;
  }
  const float tt = st->tt;
  const float N = hwWraps();
  const uint32_t pulse = SEGCOLOR(0), wave = SEGCOLOR(1), ember = SEGCOLOR(2);

  const float base = 40.0f + SEGMENT.speed / 255.0f * 120.0f;
  float bpm = base; bool flat = false;
  if (SEGMENT.check1) {
    const float ct = fmodf(tt - st->cycle, 34.0f);
    if (ct < 24.0f) bpm = base * (1.0f + 1.6f * (ct / 24.0f) * (ct / 24.0f));
    else if (ct < 29.0f) { bpm = 0.0f; flat = true; }
  }
  const int prev = (int)st->ph;
  st->ph += dts * bpm / 60.0f;
  if (st->ph > 1000.0f) st->ph -= 1000.0f;
  if ((int)st->ph != prev) {
    st->beatT = tt;
    if (st->nw == 8) { memmove(st->waves, st->waves + 1, 7 * sizeof(float)); st->nw = 7; }
    st->waves[st->nw++] = tt;
  }
  const float sb = tt - st->beatT;
  auto pk = [](float x, float w) -> float { return x < 0.0f ? 0.0f : expf(-x / w) * (1.0f - expf(-x / 0.015f)); };
  const float env = flat ? 0.0f : min(1.2f, pk(sb, 0.10f) + 0.65f * pk(sb - 0.22f, 0.09f));
  const float speed = 0.7f * (0.6f + bpm / 120.0f), wid = 0.03f + SEGMENT.custom1 / 255.0f * 0.1f;
  // drop waves that have left the tree
  for (int k = 0; k < st->nw; ) {
    if ((tt - st->waves[k]) * speed >= 1.3f) { memmove(st->waves + k, st->waves + k + 1, (st->nw - k - 1) * sizeof(float)); st->nw--; }
    else k++;
  }
  const float em = SEGMENT.custom2 / 255.0f, vk = SEGMENT.intensity / 255.0f;
  for (int i = 0; i < len; i++) {
    const float h = hwHeight(i, len), a = hwPixAng(i, h, N);
    const float ca = cos_approx(a), sa = sin_approx(a);
    const float n = hwNoise(ca * 1.2f + tt * 0.2f, h * 3.0f + sa * 1.2f);
    uint32_t c = hwColor(ember, em * (0.45f + 0.55f * n));
    const float dh = (h - 0.35f) / 0.3f;
    const float body = env * (0.3f + 0.7f * hwGauss(dh * dh));
    const float vn = hwNoise(ca * 2.2f + 3.0f, h * 7.0f + sa * 2.2f + tt * 0.03f);
    float ridge = 1.0f - fabsf(vn * 2.0f - 1.0f);
    const float r2 = ridge * ridge, r4 = r2 * r2;
    ridge = r4 * r4 * r2;  // ridge^10: only the crests of the noise become thin veins
    c = color_add(c, hwColor(pulse, body * 0.85f + ridge * vk * (0.25f + env * 1.3f)));
    const float hh = SEGMENT.check2 ? 1.0f - h : h;
    float wsum = 0.0f;
    for (int k = 0; k < st->nw; k++) {
      const float pos = (tt - st->waves[k]) * speed, dd = (hh - pos) / wid;
      if (fabsf(dd) < 3.0f) wsum += hwGauss(dd * dd) * powf(max(0.0f, 1.0f - pos / 1.3f), 1.2f);
    }
    if (flat) { const float df = (h - 0.4f) * N * 1.2f; wsum += hwGauss(df * df) * 0.28f; }
    if (wsum > 0.0f) c = color_add(c, hwColor(wave, wsum));
    SEGMENT.setPixelColor(i, c);
  }
}
static const char _data_FX_MODE_HALLOWEEN_HEART[] PROGMEM = "Halloween Possessed Heartbeat@Heart rate,Veins,Wave wd,Ember glow,Wraps,Panic,Wave from top;Pulse,Shockwave,Ember;;1;sx=70,ix=120,c1=110,c2=90,c3=12,k0=B0001A,k1=FF3A5C,k2=3A0710";
// AI: end

// AI: below section was generated by an AI
/*
 * Christmas effects for a strand wrapped in an even spiral around a cone-shaped tree.
 * They reuse the Halloween tree geometry helpers above (hwHeight, hwIndexAt, hwArc, hwBlob, ...):
 * pixel 0 is the bottom, "Tree wraps" (c3) is how many times the strand goes around the tree.
 */

// angle that spans an arc of length s (in tree heights) around the trunk at height h
static inline float xmArcToAng(float s, float h) { return s / trRad(h); }
static inline uint32_t xmOr(uint32_t c, uint32_t fallback) { return c == BLACK ? fallback : c; }
static inline float xmFrac(float x) { return x - floorf(x); }

/*
 * Christmas Candy Cane: red and white stripes that spiral around the whole tree like a candy cane
 * and slowly turn, with an optional thin pinstripe, sugar sparkles, and a wrap-on / unwrap cycle.
 */
struct XmCane { uint32_t last; float tt, ph, acc; };

void mode_xmas_candycane(void) {
  const uint16_t len = SEGLEN;
  if (len < 2 || !SEGENV.allocateData(sizeof(XmCane) + len)) { mode_static(); return; }
  XmCane* st = reinterpret_cast<XmCane*>(SEGENV.data);
  uint8_t* glint = SEGENV.data + sizeof(XmCane);
  if (SEGENV.call == 0) { memset(SEGENV.data, 0, sizeof(XmCane) + len); st->last = strip.now; }
  const float dts = hwFrame(st->last, st->tt), tt = st->tt;
  const float N = hwWraps();
  const uint32_t stripe = SEGCOLOR(0), cane = xmOr(SEGCOLOR(1), WHITE), pin = SEGCOLOR(2);

  const float S = (float)(1 + (SEGMENT.intensity * 7 + 127) / 255);  // stripes around the tree
  const float share = 0.2f + SEGMENT.custom1 / 255.0f * 0.6f;         // red part of each stripe pair
  const float T = SEGMENT.custom2 / 255.0f * 18.0f;                   // 0 = straight up, high = nearly flat rings
  st->ph += dts * SEGMENT.speed / 255.0f * 1.2f * (SEGMENT.check1 ? -1.0f : 1.0f);
  if (st->ph > 1000.0f || st->ph < -1000.0f) st->ph = fmodf(st->ph, 1.0f);
  const float e = 0.035f;

  // wrap-on / unwrap: stripes climb onto the tree, hold, then unwind from the top down
  float reveal = 2.0f;
  if (SEGMENT.check3) {
    const float c = fmodf(tt, 24.0f);
    reveal = c < 5.0f ? c / 5.0f * 1.1f : (c < 19.0f ? 1.2f : 1.1f - (c - 19.0f) / 5.0f * 1.15f);
  }

  if (SEGMENT.check2) {  // sugar sparkles
    st->acc += 30.0f * dts;
    while (st->acc >= 1.0f) { st->acc -= 1.0f; glint[hw_random16(len)] = 255; }
  }
  const uint8_t cool = (uint8_t)min(255.0f, dts * 3.0f * 255.0f + 1.0f);

  for (int i = 0; i < len; i++) {
    const float h = hwHeight(i, len);
    // stripe phase: S stripes per turn around the trunk plus a twist per unit of height (real angle when mapped)
    const float f = xmFrac(S * hwPixAz(i, h, N) + T * h - st->ph);
    // signed distance to the red band [0, share] (negative inside)
    const float d = (f < share) ? -min(f, share - f) : min(f - share, 1.0f - f);
    const float v = hwSmooth((0.5f * e - d) / e);
    uint32_t c = hwMix(cane, stripe, v);
    if (pin != BLACK) {
      const float dp = fabsf(f - (share + (1.0f - share) * 0.5f)) / 0.03f;
      if (dp < 1.5f) c = hwMix(c, pin, hwSmooth(1.5f - dp));
    }
    if (glint[i]) {
      const float g = glint[i] / 255.0f;
      c = color_add(c, hwColor(WHITE, g * g * 0.9f));
      glint[i] = glint[i] > cool ? glint[i] - cool : 0;
    }
    if (reveal < 1.5f) c = hwColor(c, hwSmooth((reveal - h) / 0.05f));
    SEGMENT.setPixelColor(i, c);
  }
}
static const char _data_FX_MODE_XMAS_CANDYCANE[] PROGMEM = "Christmas Candy Cane@Spin spd,Stripes,Red wd,Twist,Wraps,Rev,Sugar sprk,Wrap;Stripe,Cane,Pinstripe;;1;sx=60,ix=80,c1=110,c2=90,c3=12,o2=1,k0=FF0000,k1=FFFFFF,k2=000000";

// height of the strand row closest to hTarget at angle a0 (rows at one angle are 1/N apart)
static float xmRowAt(float hTarget, float a0, float N) {
  const float fa = xmFrac(a0 / HW_TAU);
  const float k = floorf(hTarget * N - fa + 0.5f);
  return (fa + k) / N;
}
// pixel on the row at height hRow, moved sideways by angle da (positive = along the strand)
static inline int xmPix(float hRow, float da, uint16_t len, float N) {
  if (trSegMapped()) { const int m = trNearest(hRow, HW_TAU * N * hRow + da, len); if (m >= 0) return m; }  // mapped tree
  int i = (int)(hwIndexAt(hRow + da / (HW_TAU * N), len) + 0.5f);
  return i < 0 ? 0 : (i > len - 1 ? len - 1 : i);
}
// shared twinkle: 0..1 bursts on a few pixels, amount 0..1 sets how many
static inline float xmTwinkle(int i, float tt, float amount, int32_t salt) {
  const float x = tt * 3.0f + hwHash2(i, salt) * 8.0f;
  if (hwHash2(i, (int32_t)x + salt) > 1.0f - amount * 0.12f) return sin_approx(xmFrac(x) * 3.14159f);
  return 0.0f;
}

/*
 * Christmas Snowman: the whole tree becomes one giant snowman. Three stacked snowballs fill the tree,
 * a striped scarf wraps the neck with a tail that flutters, and a knit beanie with a pom-pom sits on the
 * tip. His face (coal eyes, carrot nose, rosy cheeks, coal smile), buttons and stick arms are on one side
 * and can slowly turn so the face travels around the tree. He blinks and waves; the snow glitters.
 */
struct XmSnowman { uint32_t last, nextBlink, blinkT; float tt, turn; };

void mode_xmas_snowman(void) {
  const uint16_t len = SEGLEN;
  if (len < 50 || !SEGENV.allocateData(sizeof(XmSnowman))) { mode_static(); return; }
  XmSnowman* st = reinterpret_cast<XmSnowman*>(SEGENV.data);
  const uint32_t now = strip.now;
  if (SEGENV.call == 0) { memset(st, 0, sizeof(XmSnowman)); st->last = now; st->nextBlink = now + 2500; st->blinkT = now - 10000; }
  const float dts = hwFrame(st->last, st->tt), tt = st->tt;
  const float N = hwWraps();
  const uint32_t snow = xmOr(SEGCOLOR(0), WHITE), carrot = xmOr(SEGCOLOR(1), 0xFF5A00), hat = xmOr(SEGCOLOR(2), 0xD00000);
  const uint32_t cheek = 0xFF4060, stick = 0x5A2A08;

  if (SEGMENT.check1) { st->turn += dts * (0.05f + SEGMENT.speed / 255.0f * 0.6f); if (st->turn > HW_TAU) st->turn -= HW_TAU; }
  const float A0 = st->turn + trFront();  // face starts toward the street
  const float fs = 0.8f + SEGMENT.custom1 / 255.0f * 0.5f;
  const float glitter = SEGMENT.check3 ? SEGMENT.intensity / 255.0f : 0.0f;
  const float flutter = 1.0f + SEGMENT.custom2 / 255.0f * 5.0f;
  if (SEGMENT.check2 && (int32_t)(now - st->nextBlink) >= 0) { st->blinkT = now; st->nextBlink = now + 2500 + hw_random16(4000); }
  const bool blinking = SEGMENT.check2 && (now - st->blinkT) < 170;

  // face rows snap to the strand so eyes, nose and mouth always land on three different rows
  const float eyeRow = xmRowAt(0.80f, A0, N), noseRow = eyeRow - 1.0f / N, mouthRow = eyeRow - 2.0f / N;
  const float lo[3] = { 0.0f, 0.36f, 0.58f }, hi[3] = { 0.36f, 0.58f, 0.86f };
  const float tailA = A0 + 0.75f;

  for (int i = 0; i < len; i++) {
    const float h = hwHeight(i, len), a = hwPixAng(i, h, N);
    const float d = hwAngDiff(a, A0), rr = trRad(h), s = d * rr;
    const float front = 0.86f + 0.14f * cos_approx(d);
    uint32_t c;
    if (h < 0.86f) {
      const int b = h < 0.36f ? 0 : (h < 0.58f ? 1 : 2);
      const float t = (h - lo[b]) / (hi[b] - lo[b]);
      const float shade = 0.45f + 0.55f * sqrtf(max(0.0f, sin_approx(3.14159f * t)));
      c = hwColor(snow, 0.78f * shade * front);
      if (b == 2) {  // rosy cheeks
        const float dh = (h - (noseRow - 0.2f / N)) * N * 1.6f;
        for (int sd = -1; sd <= 1; sd += 2) {
          const float ds = (s - sd * 0.11f * fs) / 0.035f;
          const float v = hwGauss(dh * dh + ds * ds);
          if (v > 0.05f) c = hwMix(c, cheek, v * 0.75f);
        }
      }
      // scarf around the neck, striped
      if (h > 0.545f && h < 0.615f) c = (xmFrac(a / HW_TAU * 10.0f) < 0.6f) ? hwColor(hat, 0.9f) : hwColor(hwMix(hat, WHITE, 0.7f), 0.85f);
      // scarf tail hanging down the side, fluttering in the wind
      if (h < 0.58f && h > 0.34f) {
        const float ta = tailA + 0.1f * sin_approx(tt * flutter + h * 15.0f);
        if (fabsf(hwAngDiff(a, ta)) * rr < 0.032f) c = (xmFrac(h * 14.0f) < 0.6f) ? hwColor(hat, 0.9f) : hwColor(hwMix(hat, WHITE, 0.7f), 0.85f);
      }
    } else if (h < 0.9f) {  // beanie cuff
      c = hwColor(hwMix(hat, WHITE, 0.25f), 0.85f * (0.8f + 0.2f * cos_approx(a * 16.0f)));
    } else if (h < 0.965f) {  // beanie crown, knit ribs
      c = hwColor(hat, 0.62f + 0.3f * (0.5f + 0.5f * cos_approx(a * 12.0f)));
    } else {  // pom-pom
      c = hwColor(snow, 0.8f + 0.2f * hwNoise(i * 0.7f, tt * 2.0f));
    }
    if (glitter > 0.0f && h < 0.86f) {
      const float g = xmTwinkle(i, tt, glitter, 41);
      if (g > 0.0f) c = color_add(c, hwColor(hwMix(snow, 0x80C0FF, 0.3f), g * 0.5f));
    }
    SEGMENT.setPixelColor(i, c);
  }

  // coal eyes (two pixels each); a blink turns them to snow for a moment
  const float ea = xmArcToAng(0.065f * fs, eyeRow);
  if (!blinking) {
    for (int sd = -1; sd <= 1; sd += 2) {
      const int p = xmPix(eyeRow, sd * ea, len, N);
      SEGMENT.setPixelColor(p, BLACK); SEGMENT.setPixelColor(p + 1, BLACK);
    }
  }
  // carrot nose pointing sideways, fading to a tip
  const int np = xmPix(noseRow, 0.0f, len, N);
  const float ppw = 2.0f * (1.0f - noseRow) * (len - 1) / N;            // pixels in one wrap at nose height
  const int nl = max(2, (int)(0.11f * fs / (HW_TAU * (HW_RAD * (1.0f - noseRow) + 0.012f)) * ppw));
  for (int j = 0; j <= nl; j++) SEGMENT.setPixelColor(np + j, hwColor(carrot, 1.0f - 0.65f * j / nl));
  // coal smile
  for (int k = -2; k <= 2; k++) {
    const float hk = mouthRow + (k * k) * 0.06f / N;
    SEGMENT.setPixelColor(xmPix(hk, xmArcToAng(k * 0.035f * fs, hk), len, N), BLACK);
  }
  // coal buttons down the front: every row on the middle ball, every other row on the bottom ball
  for (float hb = xmRowAt(0.05f, A0, N); hb < 0.54f; hb += 1.0f / N) {
    if (hb < 0.03f) continue;
    if (hb < 0.36f && ((int)(hb * N + 0.5f) & 1)) continue;
    const int p = xmPix(hb, 0.0f, len, N);
    SEGMENT.setPixelColor(p, BLACK); SEGMENT.setPixelColor(p + 1, BLACK);
  }
  // stick arms out the sides of the middle ball; the right one waves
  for (int sd = -1; sd <= 1; sd += 2) {
    const float wave = (sd > 0 && SEGMENT.check2) ? 0.5f + 0.5f * sin_approx(tt * 4.0f) : 0.3f;
    for (int j = 0; j < 7; j++) {
      const float hh = 0.45f + j * (0.012f + wave * 0.014f);
      const float aa = sd * (1.45f + j * 0.07f);
      SEGMENT.setPixelColor(xmPix(xmRowAt(hh, A0 + aa, N), aa, len, N) , stick);
    }
  }
}
static const char _data_FX_MODE_XMAS_SNOWMAN[] PROGMEM = "Christmas Snowman@Turn spd,Glit,Face size,Scarf flutter,Wraps,Turn,Blink & wave,Glit;Snow,Carrot,Scarf & hat;;1;sx=60,ix=120,c2=110,c3=12,o1=1,o2=1,o3=1,k0=FFFFFF,k1=FF5A00,k2=D00000";

/*
 * Christmas Santa: the whole tree becomes Santa. Fur hem at the bottom, red velvet coat with a fur
 * strip down the front, black belt with a gold buckle, a big fluffy beard and mustache, rosy face with
 * twinkling eyes and red nose, fur hat band, red hat and pom-pom on the tip. Every so often he laughs:
 * three "ho"s that jiggle his belly and send rings of light up and down the tree.
 */
struct XmSanta { uint32_t last; float tt, turn, laughT, nextLaugh; };

void mode_xmas_santa(void) {
  const uint16_t len = SEGLEN;
  if (len < 50 || !SEGENV.allocateData(sizeof(XmSanta))) { mode_static(); return; }
  XmSanta* st = reinterpret_cast<XmSanta*>(SEGENV.data);
  if (SEGENV.call == 0) { memset(st, 0, sizeof(XmSanta)); st->last = strip.now; st->laughT = -100.0f; st->nextLaugh = 4.0f; }
  // own clock (not wrapped by hwFrame) because laugh times are stored relative to it
  uint32_t dms = strip.now - st->last; if (dms > 60) dms = 60; st->last = strip.now;
  const float dts = dms * 0.001f;
  st->tt += dts;
  if (st->tt > 20000.0f) { st->tt -= 20000.0f; st->laughT -= 20000.0f; st->nextLaugh -= 20000.0f; }
  const float tt = st->tt;
  const float N = hwWraps();
  const uint32_t suit = xmOr(SEGCOLOR(0), RED), fur = xmOr(SEGCOLOR(1), WHITE), skin = xmOr(SEGCOLOR(2), 0xFF9060);
  const uint32_t gold = 0xFFB000, rosy = 0xFF3030;

  if (SEGMENT.check2) { st->turn += dts * (0.05f + SEGMENT.speed / 255.0f * 0.6f); if (st->turn > HW_TAU) st->turn -= HW_TAU; }
  const float A0 = st->turn + trFront();  // face starts toward the street
  if (SEGMENT.check1 && tt >= st->nextLaugh) { st->laughT = tt; st->nextLaugh = tt + 8.0f + (255 - SEGMENT.intensity) / 255.0f * 22.0f; }
  const float lt = tt - st->laughT;
  float jig = 0.0f;
  for (int k = 0; k < 3; k++) { const float x = (lt - k * 0.7f) / 0.18f; jig += hwGauss(x * x); }
  const float wob = 0.02f * jig * sin_approx(tt * 26.0f);
  const float fluff = SEGMENT.custom1 / 255.0f, bells = SEGMENT.custom2 / 255.0f;
  const float eyeRow = xmRowAt(0.775f, A0, N);
  const float beltH = 0.395f + wob;

  for (int i = 0; i < len; i++) {
    const float h = hwHeight(i, len), a = hwPixAng(i, h, N);
    const float d = hwAngDiff(a, A0), rr = trRad(h), s = d * rr;
    const float ca = cos_approx(a), sa = sin_approx(a);
    const float front = 0.85f + 0.15f * cos_approx(d);
    const float furN = 1.0f - fluff * 0.35f * (1.0f - hwNoise(ca * 4.0f + tt * 0.25f, h * 26.0f + sa * 4.0f));
    const uint32_t furC = hwColor(fur, 0.8f * furN);
    const uint32_t velvet = hwColor(suit, (0.6f + 0.3f * hwNoise(ca * 2.0f + 9.0f, h * 9.0f + sa * 2.0f)) * front);
    const bool frontHalf = fabsf(d) < 1.25f;
    const float beardLow = 0.50f + 0.06f * (s / 0.18f) * (s / 0.18f) + 0.012f * cos_approx(s * 60.0f) + wob * 0.5f;
    uint32_t c;
    bool onSuit = false;
    if (h < 0.07f + wob * 0.3f) c = furC;                                    // fur hem
    else if (fabsf(h - beltH) < 0.035f) {                                    // belt and buckle
      c = BLACK;
      const float as = fabsf(s);
      if (as < 0.05f && as > 0.02f) c = hwColor(gold, 0.9f + 0.3f * jig);
    } else if (h < 0.72f && !(frontHalf && h > beardLow) && !(!frontHalf && h > 0.56f)) {  // coat
      c = velvet; onSuit = true;
      if (fabsf(s) < 0.022f && h < 0.56f) { c = furC; onSuit = false; }      // fur strip down the front
    } else if (h < 0.72f) c = furC;                                          // beard (front) / hair (back)
    else if (h < 0.80f) {                                                    // face (front), hair (back)
      if (frontHalf && fabsf(s) < 0.13f) {
        c = hwColor(skin, 0.75f);
        const float dh = (h - (eyeRow - 0.55f / N)) * N * 1.6f;              // rosy cheeks
        for (int sd = -1; sd <= 1; sd += 2) { const float ds = (s - sd * 0.085f) / 0.03f; const float v = hwGauss(dh * dh + ds * ds); if (v > 0.05f) c = hwMix(c, rosy, v * 0.7f); }
      } else c = furC;
      if (frontHalf && h < 0.735f && fabsf(s) < 0.1f) c = furC;              // mustache
    }
    else if (h < 0.85f) c = furC;                                            // hat band
    else if (h < 0.965f) { c = hwColor(suit, 0.55f + 0.3f * (0.5f + 0.5f * cos_approx(d * 2.0f + 1.0f))); onSuit = true; }  // hat
    else c = hwColor(fur, 0.85f + 0.15f * jig);                              // pom-pom
    if (onSuit && bells > 0.0f) {                                            // sleigh-bell sparkles
      const float g = xmTwinkle(i, tt, bells, 57);
      if (g > 0.0f) c = color_add(c, hwColor(gold, g * 0.8f));
    }
    // each "ho" sends a ring of light up and down from the belly
    for (int k = 0; k < 3; k++) {
      const float t = lt - k * 0.7f;
      if (t < 0.0f || t > 1.6f) continue;
      const float dd = (fabsf(h - 0.40f) - t * 0.55f) / 0.04f;
      if (fabsf(dd) < 3.0f) c = color_add(c, hwColor(fur, 0.45f * hwGauss(dd * dd) * (1.0f - t / 1.6f)));
    }
    SEGMENT.setPixelColor(i, c);
  }
  // eyes, red nose
  const float ea = xmArcToAng(0.045f, eyeRow);
  for (int sd = -1; sd <= 1; sd += 2) {
    const int p = xmPix(eyeRow, sd * ea, len, N);
    const bool squint = jig > 0.3f;   // laughing: eyes squeeze shut
    const float tw = SEGMENT.check3 ? xmTwinkle(sd + 7, tt * 0.35f, 0.6f, 3) : 0.0f;
    SEGMENT.setPixelColor(p, squint ? hwColor(skin, 0.35f) : (tw > 0.2f ? hwColor(WHITE, tw) : BLACK));
  }
  const int np = xmPix(eyeRow - 0.7f / N, 0.0f, len, N);
  SEGMENT.setPixelColor(np, hwColor(rosy, 1.0f)); SEGMENT.setPixelColor(np + 1, hwColor(rosy, 0.8f));
}
static const char _data_FX_MODE_XMAS_SANTA[] PROGMEM = "Christmas Santa@Turn spd,Laugh rate,Fur fluff,Bell sprks,Wraps,Ho ho ho,Turn,Twnk eyes;Suit,Fur & beard,Face;;1;sx=60,ix=120,c1=140,c2=100,c3=12,o1=1,o2=1,o3=1,k0=FF0000,k1=FFFFFF,k2=FF9060";

/*
 * Christmas Plaid Gift: the tree is a present wrapped in tartan paper (a real woven sett, warp and weft
 * crossing, with a twill texture), tied with a shiny ribbon down two sides and around the middle and a bow
 * on top. Optional glossy shimmer and an unwrap cycle: the paper peels off the tree along the strand,
 * revealing a glowing gift inside, then wraps back up.
 */
struct XmPlaid { uint32_t last; float tt, slide; };

// one thread color across the tartan sett at position x (0..1)
static uint32_t xmSett(float x, uint32_t p1, uint32_t p2) {
  if (x < 0.40f) return p1;
  if (x < 0.45f) return hwColor(p2, 0.25f);
  if (x < 0.70f) return p2;
  if (x < 0.74f) return hwColor(p2, 0.25f);
  if (x < 0.80f) return p1;
  if (x < 0.83f) return 0xC8C8B0;
  return p1;
}

void mode_xmas_plaid(void) {
  const uint16_t len = SEGLEN;
  if (len < 2 || !SEGENV.allocateData(sizeof(XmPlaid))) { mode_static(); return; }
  XmPlaid* st = reinterpret_cast<XmPlaid*>(SEGENV.data);
  if (SEGENV.call == 0) { memset(st, 0, sizeof(XmPlaid)); st->last = strip.now; }
  const float dts = hwFrame(st->last, st->tt), tt = st->tt;
  const float N = hwWraps();
  const uint32_t p1 = SEGCOLOR(0), p2 = xmOr(SEGCOLOR(1), 0x006020), ribbon = xmOr(SEGCOLOR(2), 0xFFC040);

  st->slide += dts * SEGMENT.speed / 255.0f * 0.3f; if (st->slide > 1000.0f) st->slide -= 1000.0f;
  const float M = (float)(4 + (SEGMENT.intensity * 12 + 127) / 255);   // checks around the tree
  const float V = 3.0f + SEGMENT.custom1 / 255.0f * 10.0f;             // checks up the tree
  const float wr = 0.02f + SEGMENT.custom2 / 255.0f * 0.05f;           // ribbon half width
  const float A0 = 0.0f;

  // unwrap cycle: 20 s wrapped, 4 s peel off from the top along the strand, 3 s open, 3 s wrap back up
  float peel = (float)len + 10.0f;
  if (SEGMENT.check1) {
    const float c = fmodf(tt, 30.0f);
    if (c >= 20.0f && c < 24.0f) peel = len * (1.0f - (c - 20.0f) / 4.0f);
    else if (c >= 24.0f && c < 27.0f) peel = -10.0f;
    else if (c >= 27.0f) peel = len * ((c - 27.0f) / 3.0f);
  }

  for (int i = 0; i < len; i++) {
    const float h = hwHeight(i, len), a = hwPixAng(i, h, N);
    uint32_t c;
    if ((float)i > peel + 6.0f) {  // the gift inside: warm glow with dense sparkles
      c = hwColor(ribbon, 0.25f + 0.15f * hwNoise(i * 0.05f, tt));
      const float g = xmTwinkle(i, tt * 2.0f, 1.0f, 77);
      if (g > 0.0f) c = color_add(c, hwColor(WHITE, g * 0.9f));
    } else {
      const float u = xmFrac(a / HW_TAU * M + st->slide), v = xmFrac(h * V);
      const uint32_t warp = xmSett(u, p1, p2), weft = xmSett(v, p1, p2);
      c = hwColor(hwMix(warp, weft, (i & 1) ? 0.35f : 0.65f), 0.7f);  // twill: threads alternate on top
      if (SEGMENT.check2) {  // glossy highlight sweeping across the paper
        const float g = (xmFrac(a / HW_TAU - h * 0.8f - tt * 0.12f) - 0.5f) / 0.05f;
        c = color_add(c, hwColor(WHITE, 0.35f * hwGauss(g * g)));
      }
      // ribbon down the front and back and around the middle, bow on top
      const float rr = HW_RAD * (1.0f - h) + 0.012f;
      const float sd = min(fabsf(hwAngDiff(a, A0)), fabsf(hwAngDiff(a, A0 + 3.14159f))) * rr;
      float rb = max(hwSmooth((wr - sd) / 0.01f), hwSmooth((wr * 0.9f - fabsf(h - 0.40f)) / 0.01f));
      if (h > 0.9f) rb = 1.0f;
      if (rb > 0.0f) {
        float sheen = 0.65f + 0.35f * sin_approx(h * 20.0f - tt * 2.0f + sd * 40.0f);
        if (h > 0.9f) sheen = (h > 0.97f) ? 1.0f : 0.5f + 0.5f * fabsf(sin_approx(2.0f * a));  // bow loops and knot
        uint32_t rc = hwColor(ribbon, sheen);
        if (SEGMENT.check3) { const float g = xmTwinkle(i, tt, 0.8f, 91); if (g > 0.0f) rc = color_add(rc, hwColor(WHITE, g)); }
        c = hwMix(c, rc, rb);
      }
      const float edge = (float)i - peel;
      if (edge > -6.0f) c = hwMix(c, WHITE, 1.0f - fabsf(edge) / 6.0f);  // the peeling edge
    }
    SEGMENT.setPixelColor(i, c);
  }
}
static const char _data_FX_MODE_XMAS_PLAID[] PROGMEM = "Christmas Plaid Gift@Slide spd,Checks around,Check hgt,Ribbon wd,Wraps,Unwrap,Shim,Bow sprk;Plaid 1,Plaid 2,Ribbon;;1;sx=40,ix=100,c1=110,c2=110,c3=12,o1=1,o2=1,o3=1,k0=C00000,k1=006020,k2=FFC040";

struct XmClock { uint32_t last; float tt; };

/*
 * Christmas Dressed Tree: the lights become a fully decorated tree. Glowing needles with a gentle breeze
 * shimmer, warm fairy lights twinkling throughout, a tinsel garland spiraling down at its own slant,
 * glossy ornaments with a moving highlight, a glowing star on top, and a soft wave of light that rolls
 * up the tree now and then.
 */
void mode_xmas_dressed(void) {
  const uint16_t len = SEGLEN;
  if (len < 2 || !SEGENV.allocateData(sizeof(XmClock))) { mode_static(); return; }
  XmClock* st = reinterpret_cast<XmClock*>(SEGENV.data);
  if (SEGENV.call == 0) { memset(st, 0, sizeof(XmClock)); st->last = strip.now; }
  hwFrame(st->last, st->tt);
  const float tt = st->tt;
  const float N = hwWraps();
  const uint32_t tinsel = SEGCOLOR(0), orn1 = xmOr(SEGCOLOR(1), RED), orn2 = xmOr(SEGCOLOR(2), 0x2050FF);
  const uint32_t needle = 0x10A030, warm = 0xFFB060;
  const float spd = 0.3f + SEGMENT.speed / 255.0f * 2.0f;
  const float glow = 0.25f + SEGMENT.custom1 / 255.0f * 0.75f;
  const float G = 4.0f, wt = (0.3f + SEGMENT.custom2 / 255.0f * 0.5f) / N;
  const float wave = fmodf(tt * spd * 0.12f, 1.6f) - 0.2f;   // rolling light wave position

  for (int i = 0; i < len; i++) {
    const float h = hwHeight(i, len), a = hwPixAng(i, h, N);
    const float ca = cos_approx(a), sa = sin_approx(a);
    const float n = hwNoise(ca * 3.0f + tt * 0.15f, h * 14.0f + sa * 3.0f);
    const float dw = (h - wave) / 0.08f;
    const float lift = 1.0f + 0.5f * hwGauss(dw * dw);
    uint32_t c = hwColor(needle, glow * (0.35f + 0.65f * n) * lift);
    if (SEGMENT.check2 && hwHash2(i, 21) > 0.86f) {  // warm fairy lights
      const float r = hwHash2(i, 22);
      c = color_add(c, hwColor(warm, (0.55f + 0.45f * sin_approx(tt * (0.8f + 2.0f * r) * spd + r * 40.0f)) * lift));
    }
    if (SEGMENT.check1) {  // tinsel garland spiral
      const float f = xmFrac(a / HW_TAU - h * G), du = min(f, 1.0f - f) / G / wt;
      if (du < 2.5f) {
        const float gv = hwGauss(du * du);
        const float sh = 0.55f + 0.45f * hwHash2(i, (int32_t)(tt * 14.0f)) + 0.4f * powf(0.5f + 0.5f * sin_approx(a * 3.0f - tt * spd * 3.0f), 6.0f);
        c = hwMix(c, hwColor(tinsel, sh * 0.8f), gv);
      }
    }
    if (SEGMENT.check3 && h > 0.9f) {  // star on top
      const float k = hwSmooth((h - 0.9f) / 0.07f);
      c = hwMix(c, hwColor(hwMix(tinsel, WHITE, 0.5f), 0.8f + 0.2f * sin_approx(tt * 3.0f)), k);
    }
    SEGMENT.setPixelColor(i, c);
  }
  // ornaments with a glossy highlight that slowly drifts as if the room light moves
  const int K = 6 + (SEGMENT.intensity * 34 + 127) / 255;
  const float hl = 0.012f + 0.008f * sin_approx(tt * 0.5f);
  for (int k = 0; k < K; k++) {
    const float hk = 1.0f - sqrtf(1.0f - hwHash2(k, 31) * 0.8f) - 0.02f;
    if (hk < 0.04f) continue;
    const float ak = HW_TAU * hwHash2(k, 32);
    hwBlob(len, N, hk, ak, 0.55f / N, 0.035f, (k & 1) ? orn2 : orn1, 1.0f);
    hwBlob(len, N, hk + 0.25f / N, ak - xmArcToAng(hl, hk), 0.3f / N, 0.01f, WHITE, 0.55f);
  }
}
static const char _data_FX_MODE_XMAS_DRESSED[] PROGMEM = "Christmas Dressed Tree@Shim spd,Ornaments,Needle glow,Tinsel wd,Wraps,Tinsel garl,Twnk lts,Star on top;Tinsel,Orn 1,Orn 2;;1;sx=90,ix=140,c1=150,c2=50,c3=12,o1=1,o2=1,o3=1,k0=FFC030,k1=FF0000,k2=2050FF";

/*
 * Christmas Frost: under a deep night sky, frost crystals creep up the tree along branching veins, each
 * pixel flashing as it freezes. Blizzard gusts sweep around the tree in white streaks, frozen pixels catch
 * glints of light, and then it thaws from the top down with dripping sparkles before freezing again.
 */
struct XmFrost { uint32_t last; float tt, F, pt; uint8_t phase; };

void mode_xmas_frost(void) {
  const uint16_t len = SEGLEN;
  if (len < 2 || !SEGENV.allocateData(sizeof(XmFrost))) { mode_static(); return; }
  XmFrost* st = reinterpret_cast<XmFrost*>(SEGENV.data);
  if (SEGENV.call == 0) { memset(st, 0, sizeof(XmFrost)); st->last = strip.now; }
  const float dts = hwFrame(st->last, st->tt), tt = st->tt;
  const float N = hwWraps();
  const uint32_t frost = SEGCOLOR(0), glint = xmOr(SEGCOLOR(1), WHITE), sky = xmOr(SEGCOLOR(2), 0x001040);

  // phases: 0 freeze, 1 hold, 2 thaw, 3 short pause
  const float rate = 0.04f + SEGMENT.speed / 255.0f * 0.2f;
  st->pt += dts;
  if (st->phase == 0) { st->F += rate * dts; if (st->F >= 1.15f) { st->F = 1.15f; st->phase = 1; st->pt = 0.0f; } }
  else if (st->phase == 1) { if (SEGMENT.check3 && st->pt > 3.0f + SEGMENT.custom2 / 255.0f * 37.0f) { st->phase = 2; st->pt = 0.0f; } }
  else if (st->phase == 2) { st->F -= rate * 1.4f * dts; if (st->F <= -0.05f) { st->F = -0.05f; st->phase = 3; st->pt = 0.0f; } }
  else if (st->pt > 2.0f) { st->phase = 0; st->pt = 0.0f; }
  const float F = st->F;
  const float det = 1.5f + SEGMENT.custom1 / 255.0f * 4.0f;
  const float gust = SEGMENT.check1 ? SEGMENT.intensity / 255.0f : 0.0f;
  const float wa = tt * 0.9f;

  for (int i = 0; i < len; i++) {
    const float h = hwHeight(i, len), a = hwPixAng(i, h, N);
    const float ca = cos_approx(a), sa = sin_approx(a);
    uint32_t c = hwColor(sky, 0.25f + 0.25f * hwNoise(ca * 1.2f + tt * 0.05f, h * 3.0f + sa * 1.2f));
    const float rn = hwNoise(ca * det + 7.0f, h * det * 3.0f + sa * det);
    const float ridge = 1.0f - fabsf(rn * 2.0f - 1.0f);
    const float thr = 0.7f * h + 0.3f * (1.0f - ridge);  // veins (ridge crests) freeze first
    const float e = F - thr;
    if (e > 0.0f) {
      const float r3 = ridge * ridge * ridge;
      c = hwColor(frost, 0.35f + 0.5f * r3);
      if (e < 0.04f && st->phase == 0) c = hwMix(c, glint, 1.0f - e / 0.04f);  // freezing front flashes
      if (SEGMENT.check2) { const float g = xmTwinkle(i, tt, 0.6f, 13); if (g > 0.0f) c = color_add(c, hwColor(glint, g * 0.8f)); }
    } else if (st->phase == 2 && e > -0.05f) {  // just thawed: a drop of meltwater
      c = color_add(c, hwColor(hwMix(sky, WHITE, 0.6f), 0.5f * (1.0f + e / 0.05f)));
    }
    if (gust > 0.0f) {  // blizzard streaks sweeping around the tree
      const float ga = a - wa;
      const float w = hwNoise(cos_approx(ga) * 2.0f + 3.0f, h * 10.0f + sin_approx(ga) * 2.0f + tt * 0.3f);
      const float pulse = 0.5f + 0.5f * sin_approx(tt * 0.4f);
      if (w > 0.58f) c = color_add(c, hwColor(WHITE, (w - 0.58f) * 2.4f * gust * pulse));
    }
    SEGMENT.setPixelColor(i, c);
  }
}
static const char _data_FX_MODE_XMAS_FROST[] PROGMEM = "Christmas Frost@Freeze spd,Blizzard gusts,Crystal detail,Hold time,Wraps,Blizzard,Glints,Thaw & rpt;Frost,Glint,Night sky;;1;sx=80,ix=120,c1=120,c2=90,c3=12,o1=1,o2=1,o3=1,k0=A0E0FF,k1=FFFFFF,k2=001040";

/*
 * Christmas Light Show: a choreographed show that steps through six full-tree scenes built for a cone,
 * crossfading between them: curtains sweeping around the tree, rings rising, woven counter-spirals,
 * blocks flipping colors, color pouring down from the star, and a sparkle storm. Optional beat flash.
 */
struct XmShow { uint32_t last; float tt, st; uint8_t scene, prev; };

static uint32_t xmShowScene(uint8_t k, int i, float h, float a, float t, float sp, float e, const uint32_t* c) {
  switch (k) {
    case 0: {  // curtains wiping around the tree
      const float x = a / HW_TAU * 6.0f + t * sp * 0.5f; const int n = (int)floorf(x);
      return hwMix(c[((n % 3) + 3) % 3], c[(((n + 1) % 3) + 3) % 3], hwSmooth((xmFrac(x) - (1.0f - e)) / e));
    }
    case 1: {  // rings rising
      const float x = h * 5.0f - t * sp * 0.8f; const int n = (int)floorf(x);
      return hwMix(c[((n % 3) + 3) % 3], c[(((n + 1) % 3) + 3) % 3], hwSmooth((xmFrac(x) - (1.0f - e)) / e));
    }
    case 2: {  // woven counter-spirals
      const float x = a / HW_TAU * 3.0f - h * 8.0f + t * sp; const int n = (int)floorf(x);
      const uint32_t base = hwMix(c[((n % 3) + 3) % 3], c[(((n + 1) % 3) + 3) % 3], hwSmooth((xmFrac(x) - (1.0f - e)) / e));
      return hwColor(base, 0.55f + 0.45f * cos_approx(HW_TAU * (a / HW_TAU * 2.0f + h * 6.0f - t * sp * 0.7f)));
    }
    case 3: {  // blocks: 4 sides x 3 tiers flipping colors on the beat
      const int tier = min(2, (int)(h * 3.0f)), quad = (int)(xmFrac(a / HW_TAU + 0.125f) * 4.0f);
      const float bt = t * sp * 1.5f; const int beat = (int)bt;
      const int blk = tier * 4 + quad;
      const uint32_t col = c[(int)(hwHash2(blk, beat) * 3.0f) % 3];
      return color_add(col, hwColor(WHITE, 0.6f * max(0.0f, 1.0f - xmFrac(bt) * 4.0f) * (hwHash2(blk, beat + 99) > 0.5f ? 1.0f : 0.0f)));
    }
    case 4: {  // colors pour down from the top one after another
      const float x = t * sp * 0.4f; const int n = (int)floorf(x); const float p = xmFrac(x) * 1.2f;
      const float edge = 1.0f - p;
      const uint32_t now = c[n % 3], before = c[(n + 2) % 3];
      const float dd = (h - edge) / 0.03f;
      return color_add(h > edge ? now : before, hwColor(WHITE, 0.8f * hwGauss(dd * dd)));
    }
    default: {  // sparkle storm over two halves that trade places
      const float side = cos_approx(a - t * sp * 0.6f);
      uint32_t col = hwMix(c[0], c[1], hwSmooth(side / e * 0.5f + 0.5f));
      const float g = xmTwinkle(i, t * 2.0f, 1.0f, 5);
      if (g > 0.0f) col = color_add(col, hwColor(c[2], g));
      return col;
    }
  }
}

void mode_xmas_lightshow(void) {
  const uint16_t len = SEGLEN;
  if (len < 2 || !SEGENV.allocateData(sizeof(XmShow))) { mode_static(); return; }
  XmShow* st = reinterpret_cast<XmShow*>(SEGENV.data);
  if (SEGENV.call == 0) { memset(st, 0, sizeof(XmShow)); st->last = strip.now; st->prev = 5; }
  const float dts = hwFrame(st->last, st->tt), tt = st->tt;
  const float N = hwWraps();
  const uint32_t c[3] = { SEGCOLOR(0), xmOr(SEGCOLOR(1), 0x00C000), xmOr(SEGCOLOR(2), WHITE) };
  const float sp = 0.4f + SEGMENT.speed / 255.0f * 1.6f;
  const float sceneLen = 4.0f + SEGMENT.intensity / 255.0f * 12.0f;
  const float e = 0.03f + SEGMENT.custom2 / 255.0f * 0.3f;
  const float spark = SEGMENT.custom1 / 255.0f;

  st->st += dts;
  if (st->st >= sceneLen) {
    st->st = 0.0f; st->prev = st->scene;
    if (SEGMENT.check1) { uint8_t nx = hw_random8(5); st->scene = nx >= st->scene ? nx + 1 : nx; }
    else st->scene = (st->scene + 1) % 6;
  }
  const float fade = hwSmooth(st->st / 0.8f);
  const float beat = SEGMENT.check2 ? 0.75f + 0.25f * expf(-xmFrac(tt * sp) * 6.0f) : 1.0f;

  for (int i = 0; i < len; i++) {
    const float h = hwHeight(i, len), a = hwPixAng(i, h, N);
    uint32_t col = xmShowScene(st->scene, i, h, a, st->st, sp, e, c);
    if (fade < 1.0f) col = hwMix(xmShowScene(st->prev, i, h, a, st->st + sceneLen, sp, e, c), col, fade);
    col = hwColor(col, 0.8f * beat);
    if (SEGMENT.check3 && spark > 0.0f) { const float g = xmTwinkle(i, tt, spark, 61); if (g > 0.0f) col = color_add(col, hwColor(WHITE, g)); }
    SEGMENT.setPixelColor(i, col);
  }
}
static const char _data_FX_MODE_XMAS_LIGHTSHOW[] PROGMEM = "Christmas Light Show@Show spd,Scene len,Sprks,Edge soft,Wraps,Rnd order,Beat flash,Sprk accent;C1,C2,C3;;1;sx=120,ix=100,c1=80,c2=60,c3=12,o2=1,o3=1,k0=FF0000,k1=00C000,k2=FFFFFF";
// AI: end

// AI: below section was generated by an AI
/*
 * Christmas light show style effects: the whole tree changes color together with sparkles on top.
 * Same tree geometry as the effects above (hwHeight, hwArc, hwBlob, ...): pixel 0 is the bottom,
 * "Tree wraps" (c3) is how many times the strand goes around the tree. Each effect steps through its
 * three colors; a color slot left black falls back to the effect's default color.
 * They use the freed sound-reactive IDs 128-133 so effect slots 247-254 stay open.
 */
// next color slot (0..2): in order, or at random but never the same one twice in a row
static inline uint8_t xsNext(uint8_t cur, bool rnd) { return rnd ? (uint8_t)((cur + 1 + hw_random8(2)) % 3) : (uint8_t)((cur + 1) % 3); }
static inline void xsColors(uint32_t* c, uint32_t d0, uint32_t d1, uint32_t d2) { c[0] = xmOr(SEGCOLOR(0), d0); c[1] = xmOr(SEGCOLOR(1), d1); c[2] = xmOr(SEGCOLOR(2), d2); }
// steady per-pixel sparkle: 0..1 bursts, p = share of pixels lit at a time (0..1), rate = bursts per second
static inline float xsSpark(int i, float tt, float p, float rate, int32_t salt) {
  const float x = tt * rate + hwHash2(i, salt) * 16.0f;
  if (hwHash2(i, (int32_t)x + salt) < p) return sin_approx(xmFrac(x) * 3.14159f);
  return 0.0f;
}
// start new sparkles in a decaying sparkle buffer at perSec sparkles per second
static inline void xsSpawn(uint8_t* g, uint16_t len, float& acc, float perSec, float dts) {
  acc += perSec * dts; if (acc > 400.0f) acc = 400.0f;
  while (acc >= 1.0f) { acc -= 1.0f; g[hw_random16(len)] = 255; }
}
static inline uint8_t xsCool(float dts, float perSec) { return (uint8_t)min(255.0f, dts * perSec * 255.0f + 1.0f); }

/*
 * Christmas Color Breath Glitter: the whole tree slowly fades from one color to the next. Glitter is
 * thickest while a color is held and thins out during the crossfade, with an optional dim "breath".
 */
struct XsBreath { uint32_t last; float tt, p, acc; uint8_t idx, nxt; };

void mode_xmas_breath(void) {
  const uint16_t len = SEGLEN;
  if (len < 2 || !SEGENV.allocateData(sizeof(XsBreath) + len)) { mode_static(); return; }
  XsBreath* st = reinterpret_cast<XsBreath*>(SEGENV.data);
  uint8_t* g = SEGENV.data + sizeof(XsBreath);
  if (SEGENV.call == 0) { memset(SEGENV.data, 0, sizeof(XsBreath) + len); st->last = strip.now; st->nxt = 1; }
  const float dts = hwFrame(st->last, st->tt);
  uint32_t c[3]; xsColors(c, 0xFF0000, 0x00C000, 0xFFB000);

  const float T = 2.0f + (255 - SEGMENT.speed) / 255.0f * 10.0f;  // seconds per color
  const float hold = SEGMENT.custom1 / 255.0f * 0.8f;              // share of that time spent holding
  st->p += dts / T;
  if (st->p >= 1.0f) { st->p = 0.0f; st->idx = st->nxt; st->nxt = xsNext(st->idx, SEGMENT.check3); }
  const float m = hwSmooth((st->p - hold) / (1.0f - hold + 0.001f));
  const float dip = sin_approx(m * 3.14159f);
  const float bright = SEGMENT.check2 ? 1.0f - 0.7f * dip : 1.0f;
  const uint32_t now = hwMix(c[st->idx], c[st->nxt], m);
  const uint32_t base = hwColor(now, 0.8f * bright);
  const uint32_t spk = SEGMENT.check1 ? WHITE : hwMix(now, WHITE, 0.6f);
  xsSpawn(g, len, st->acc, SEGMENT.intensity / 255.0f * len * 0.6f * (1.0f - dip), dts);
  const uint8_t cool = xsCool(dts, 1.0f + SEGMENT.custom2 / 255.0f * 6.0f);

  for (int i = 0; i < len; i++) {
    uint32_t col = base;
    if (g[i]) { const float v = g[i] / 255.0f; col = color_add(col, hwColor(spk, v * v)); g[i] = g[i] > cool ? g[i] - cool : 0; }
    SEGMENT.setPixelColor(i, col);
  }
}
static const char _data_FX_MODE_XMAS_BREATH[] PROGMEM = "Christmas Color Breath Glitter@Breath spd,Glit,Hold,Sprk fade,,White glit,Dim between,Rnd order;C1,C2,C3;;1;sx=110,ix=130,c1=110,c2=100,o2=1,k0=FF0000,k1=00C000,k2=FFB000";


/*
 * Christmas Shimmer Wipe: each new color sweeps up (or down) the tree behind a dense band of sparkles,
 * holds, then the next one comes. The edge can alternate direction or lean into a spiral.
 */
struct XsWipe { uint32_t last; float tt, F, hold; uint8_t idx, prev, dir, phase; };

void mode_xmas_shimmerwipe(void) {
  const uint16_t len = SEGLEN;
  if (len < 2 || !SEGENV.allocateData(sizeof(XsWipe))) { mode_static(); return; }
  XsWipe* st = reinterpret_cast<XsWipe*>(SEGENV.data);
  if (SEGENV.call == 0) { memset(st, 0, sizeof(XsWipe)); st->last = strip.now; st->phase = 1; st->dir = SEGMENT.check1; }
  const float dts = hwFrame(st->last, st->tt), tt = st->tt;
  const float N = hwWraps();
  uint32_t c[3]; xsColors(c, 0xFF0000, 0x00C000, 0xFFB000);

  const float w = 0.03f + SEGMENT.custom1 / 255.0f * 0.15f;
  const float tilt = SEGMENT.check3 ? 0.15f : 0.0f;
  if (st->phase == 0) {
    st->F += dts * (0.08f + SEGMENT.speed / 255.0f * 0.6f);
    if (st->F > 1.0f + tilt + 3.0f * w) { st->phase = 1; st->hold = 0.0f; }
  } else {
    st->hold += dts;
    if (st->hold > 0.5f + SEGMENT.custom2 / 255.0f * 9.5f) {
      st->phase = 0; st->prev = st->idx; st->idx = xsNext(st->idx, false); st->F = -tilt - 3.0f * w;
      st->dir = SEGMENT.check2 ? !st->dir : SEGMENT.check1;
    }
  }
  const float spk = SEGMENT.intensity / 255.0f;

  for (int i = 0; i < len; i++) {
    const float h = hwHeight(i, len);
    uint32_t col;
    if (st->phase == 0) {
      const float y = (st->dir ? 1.0f - h : h) + tilt * sin_approx(hwPixAng(i, h, N));
      const float d = (y - st->F) / w;  // negative = already behind the edge
      col = hwColor(hwMix(c[st->idx], c[st->prev], hwSmooth(d * 0.5f + 0.5f)), 0.8f);
      const float glow = hwGauss(d * d);
      col = color_add(col, hwColor(WHITE, 0.25f * glow));
      const float s = xsSpark(i, tt, spk * glow, 6.0f, 17);
      if (s > 0.0f) col = color_add(col, hwColor(WHITE, s));
    } else col = hwColor(c[st->idx], 0.8f);
    SEGMENT.setPixelColor(i, col);
  }
}
static const char _data_FX_MODE_XMAS_SHIMMERWIPE[] PROGMEM = "Christmas Shimmer Wipe@Wipe spd,Edge sprks,Edge wd,Hold time,Wraps,Top down,Alt dir,Spiral edge;C1,C2,C3;;1;sx=90,ix=200,c1=80,c2=80,c3=12,o2=1,k0=FF0000,k1=00C000,k2=FFB000";


/*
 * Christmas Twinkle Swap: the tree is one color; one pixel at a time sparkles and settles into the
 * next color, so over a few seconds the whole tree changes one twinkle at a time.
 */
struct XsSwap { uint32_t last; float tt, t; uint16_t n; uint8_t idx, prev, phase; };

void mode_xmas_twinkleswap(void) {
  const uint16_t len = SEGLEN;
  if (len < 2 || !SEGENV.allocateData(sizeof(XsSwap))) { mode_static(); return; }
  XsSwap* st = reinterpret_cast<XsSwap*>(SEGENV.data);
  if (SEGENV.call == 0) { memset(st, 0, sizeof(XsSwap)); st->last = strip.now; st->phase = 1; }
  const float dts = hwFrame(st->last, st->tt), tt = st->tt;
  uint32_t c[3]; xsColors(c, 0xFF0000, 0x00C000, 0x2060FF);

  const float T = 1.5f + (255 - SEGMENT.speed) / 255.0f * 12.0f;   // time for the swap to cover the tree
  const float tw = 0.25f + SEGMENT.custom1 / 255.0f * 1.5f;         // length of one twinkle
  const float hold = 0.5f + SEGMENT.intensity / 255.0f * 14.5f;
  st->t += dts;
  if (st->phase == 0 && st->t > T + tw) { st->phase = 1; st->t = 0.0f; }
  else if (st->phase == 1 && st->t > hold) { st->phase = 0; st->t = 0.0f; st->prev = st->idx; st->idx = xsNext(st->idx, SEGMENT.check1); st->n++; }
  const uint32_t base = hwColor(c[st->idx], 0.8f);
  const float idle = SEGMENT.custom2 / 255.0f * 0.06f;

  for (int i = 0; i < len; i++) {
    uint32_t col = base;
    if (st->phase == 0) {
      const float u = SEGMENT.check2 ? 0.75f * hwHeight(i, len) + 0.25f * hwHash2(i, st->n) : hwHash2(i, st->n);
      const float e = (st->t - u * T) / tw;
      if (e < 0.0f) col = hwColor(c[st->prev], 0.8f);
      else if (e < 1.0f) {
        const float gv = e < 0.15f ? e / 0.15f : 1.0f - (e - 0.15f) / 0.85f;
        const uint32_t spark = SEGMENT.check3 ? hwMix(WHITE, c[st->idx], hwSmooth(e)) : hwMix(c[st->idx], WHITE, 0.5f);
        col = hwMix(base, spark, gv);
      }
    } else if (idle > 0.0f) {
      const float s = xsSpark(i, tt, idle, 2.0f, 23);
      if (s > 0.0f) col = color_add(col, hwColor(hwMix(c[st->idx], WHITE, 0.6f), s));
    }
    SEGMENT.setPixelColor(i, col);
  }
}
static const char _data_FX_MODE_XMAS_TWINKLESWAP[] PROGMEM = "Christmas Twinkle Swap@Swap spd,Hold time,Twnk len,Idle twnks,,Rnd order,Bottom up,White hot;C1,C2,C3;;1;sx=120,ix=90,c1=90,c2=70,o3=1,k0=FF0000,k1=00C000,k2=2060FF";


/*
 * Christmas Snow Globe: a deep base color that slowly shifts between two colors, with snowflakes
 * drifting down the tree. Optional swirl, an occasional shake that sends the snow flying, and a drift.
 */
#define XS_FLAKES 60
struct XsFlake { float h, a, v, d; };
struct XsGlobe { uint32_t last; float tt, ph, shake, nextShake; XsFlake f[XS_FLAKES]; };

void mode_xmas_snowglobe(void) {
  const uint16_t len = SEGLEN;
  if (len < 2 || !SEGENV.allocateData(sizeof(XsGlobe))) { mode_static(); return; }
  XsGlobe* st = reinterpret_cast<XsGlobe*>(SEGENV.data);
  if (SEGENV.call == 0) {
    memset(st, 0, sizeof(XsGlobe)); st->last = strip.now; st->nextShake = 8.0f;
    for (int k = 0; k < XS_FLAKES; k++) { XsFlake& f = st->f[k]; f.h = hwRand(); f.a = hwRand() * HW_TAU; f.v = 0.6f + 0.8f * hwRand(); f.d = (hwRand() - 0.5f) * 0.6f; }
  }
  const float dts = hwFrame(st->last, st->tt), tt = st->tt;
  const float N = hwWraps();
  uint32_t c[3]; xsColors(c, 0x0020C0, 0xA00000, 0xFFFFFF);

  const int nf = 6 + SEGMENT.intensity * (XS_FLAKES - 6) / 255;
  const float fall = 0.03f + SEGMENT.speed / 255.0f * 0.25f;
  st->ph += dts * (0.02f + SEGMENT.custom1 / 255.0f * 0.3f);
  if (st->ph > 1000.0f) st->ph -= 1000.0f;
  if (SEGMENT.check2) {
    if (st->nextShake - tt > 60.0f) st->nextShake = tt + 5.0f;  // clock wrapped
    if (tt >= st->nextShake) { st->shake = 1.0f; st->nextShake = tt + 12.0f + hwRand() * 10.0f; }
  }
  st->shake = max(0.0f, st->shake - dts * 0.5f);
  for (int k = 0; k < nf; k++) {
    XsFlake& f = st->f[k];
    f.h -= fall * f.v * dts * (1.0f - 2.2f * st->shake);
    f.a += (f.d + (SEGMENT.check1 ? 0.6f : 0.0f) + 4.0f * st->shake * (f.d > 0.0f ? 1.0f : -1.0f)) * dts;
    if (f.a > HW_TAU) f.a -= HW_TAU; else if (f.a < 0.0f) f.a += HW_TAU;
    if (f.h < -0.03f) { f.h = 1.03f; f.a = hwRand() * HW_TAU; }
    else if (f.h > 1.04f) f.h = -0.02f;
  }

  const uint32_t bc = hwMix(c[0], c[1], 0.5f - 0.5f * cos_approx(HW_TAU * st->ph));
  const float glow = 0.2f + SEGMENT.custom2 / 255.0f * 0.6f;
  const uint32_t drift = hwColor(c[2], 0.7f);
  for (int i = 0; i < len; i++) {
    const float h = hwHeight(i, len);
    uint32_t col = hwColor(bc, glow * (0.75f + 0.25f * (1.0f - h)) * (0.85f + 0.15f * hwNoise(i * 0.05f, tt * 0.5f)));
    if (SEGMENT.check3 && h < 0.1f) col = hwMix(col, drift, hwSmooth((0.1f - h) / 0.07f) * (0.6f + 0.25f * hwNoise(i * 0.3f, tt * 0.7f)));
    SEGMENT.setPixelColor(i, col);
  }
  for (int k = 0; k < nf; k++) hwBlob(len, N, st->f[k].h, st->f[k].a, 0.4f / N, 0.014f, c[2], 0.9f);
}
static const char _data_FX_MODE_XMAS_SNOWGLOBE[] PROGMEM = "Christmas Snow Globe@Snowfall spd,Snow amt,Color spd,Base glow,Wraps,Swirl,Shake,Snow drift;Base 1,Base 2,Snow;;1;sx=70,ix=150,c1=60,c2=110,c3=12,o2=1,o3=1,k0=0020C0,k1=A00000,k2=FFFFFF";

/*
 * Christmas Aurora Wash: slow green, teal and purple curtains roll around the tree over a night sky,
 * with faint stars showing through the dark gaps and an occasional shooting star.
 */
struct XsAurora { uint32_t last; float tt, ph, star, starV, starEnd, nextStar; };

void mode_xmas_aurora(void) {
  const uint16_t len = SEGLEN;
  if (len < 2 || !SEGENV.allocateData(sizeof(XsAurora))) { mode_static(); return; }
  XsAurora* st = reinterpret_cast<XsAurora*>(SEGENV.data);
  if (SEGENV.call == 0) { memset(st, 0, sizeof(XsAurora)); st->last = strip.now; st->nextStar = 3.0f; }
  const float dts = hwFrame(st->last, st->tt), tt = st->tt;
  const float N = hwWraps();
  uint32_t c[3]; xsColors(c, 0x20FF60, 0x00C0B0, 0x8020FF);

  st->ph += dts * (0.02f + SEGMENT.speed / 255.0f * 0.25f) * (SEGMENT.check1 ? -1.0f : 1.0f);
  if (st->ph > 1000.0f || st->ph < -1000.0f) st->ph = fmodf(st->ph, 1.0f);
  const float K = (float)(1 + SEGMENT.custom1 * 4 / 255);
  const float contrast = 1.0f + SEGMENT.custom2 / 255.0f * 3.0f;
  const float stars = SEGMENT.intensity / 255.0f * 0.05f;
  const uint32_t night = RGBW32(0, 4, 16, 0);

  for (int i = 0; i < len; i++) {
    const float h = hwHeight(i, len), a = hwPixAng(i, h, N);
    const float ca = cos_approx(a), sa = sin_approx(a);
    const float nz = hwNoise(ca * 1.3f + st->ph * 3.0f, h * 2.5f + sa * 1.3f);
    float band = 0.5f + 0.5f * sin_approx(a * K + h * 4.0f - st->ph * HW_TAU + nz * 3.0f);
    if (SEGMENT.check3) band *= 0.65f + 0.35f * sin_approx(a * K * 5.0f + nz * 8.0f + tt * 0.7f);
    const float I = powf(band, contrast) * (0.55f + 0.45f * nz);
    const float q = hwNoise(ca * 0.9f - st->ph * 2.0f, h * 1.5f + sa * 0.9f + 5.0f) * 2.0f;
    const uint32_t ac = q < 1.0f ? hwMix(c[0], c[1], q) : hwMix(c[1], c[2], q - 1.0f);
    uint32_t col = color_add(night, hwColor(ac, I * 0.9f));
    if (stars > 0.0f) { const float s = xsSpark(i, tt, stars, 1.5f, 71) * (1.0f - I); if (s > 0.0f) col = color_add(col, hwColor(WHITE, s)); }
    SEGMENT.setPixelColor(i, col);
  }

  if (SEGMENT.check2) {  // shooting star racing down the strand
    if (st->nextStar - tt > 30.0f) st->nextStar = tt + 3.0f;
    if (st->starV == 0.0f && tt >= st->nextStar) {
      st->star = (float)(len - 1 - hw_random16(len / 3 + 1)); st->starEnd = st->star - 120.0f - hwRand() * 100.0f;
      st->starV = 250.0f + hwRand() * 250.0f;
    }
    if (st->starV > 0.0f) {
      st->star -= st->starV * dts;
      if (st->star < st->starEnd || st->star < 0.0f) { st->starV = 0.0f; st->nextStar = tt + 3.0f + hwRand() * 7.0f; }
      else for (int j = 0; j < 20; j++) {
        const int p = (int)st->star + j;
        if (p >= 0 && p < len) { const float v = 1.0f - j / 20.0f; SEGMENT.addPixelColor(p, hwColor(WHITE, v * v)); }
      }
    }
  }
}
static const char _data_FX_MODE_XMAS_AURORA[] PROGMEM = "Christmas Aurora Wash@Drift spd,Stars,Bands,Contrast,Wraps,Rev drift,Shooting stars,Curtain ripple;Aurora 1,Aurora 2,Aurora 3;;1;sx=70,ix=110,c1=100,c2=110,c3=12,o2=1,o3=1,k0=20FF60,k1=00C0B0,k2=8020FF";


/*
 * Christmas Tinsel Shimmer: every pixel flickers in brightness on top of a slowly changing color,
 * so the whole tree looks wrapped in reflective tinsel. Optional silver shine and a light sweep.
 */
struct XsTinsel { uint32_t last; float tt, p; uint8_t idx, nxt; };

void mode_xmas_tinsel(void) {
  const uint16_t len = SEGLEN;
  if (len < 2 || !SEGENV.allocateData(sizeof(XsTinsel))) { mode_static(); return; }
  XsTinsel* st = reinterpret_cast<XsTinsel*>(SEGENV.data);
  if (SEGENV.call == 0) { memset(st, 0, sizeof(XsTinsel)); st->last = strip.now; st->nxt = 1; }
  const float dts = hwFrame(st->last, st->tt), tt = st->tt;
  const float N = hwWraps();
  uint32_t c[3]; xsColors(c, 0xFF0000, 0x00C000, 0x2060FF);

  st->p += dts / (3.0f + (255 - SEGMENT.custom1) / 255.0f * 27.0f);
  if (st->p >= 1.0f) { st->p = 0.0f; st->idx = st->nxt; st->nxt = xsNext(st->idx, SEGMENT.check2); }
  const uint32_t base = hwMix(c[st->idx], c[st->nxt], hwSmooth((st->p - 0.75f) / 0.25f));
  const uint32_t shine = hwMix(base, WHITE, 0.5f);
  const float spd = (0.5f + SEGMENT.speed / 255.0f * 4.0f) * 2.0f;
  const float depth = SEGMENT.intensity / 255.0f * 0.8f;
  const float glints = SEGMENT.custom2 / 255.0f * 0.05f;
  const float aS = tt * 0.9f;

  for (int i = 0; i < len; i++) {
    const float nz = hwNoise(i * 1.7f, tt * spd), v = nz * nz;
    uint32_t col = hwColor(base, 0.8f * (1.0f - depth * (1.0f - v)));
    if (SEGMENT.check3 && nz > 0.75f) col = hwMix(col, WHITE, (nz - 0.75f) * 2.4f);
    if (SEGMENT.check1) { const float d = hwAngDiff(hwPixAng(i, hwHeight(i, len), N), aS); col = color_add(col, hwColor(shine, 0.5f * hwGauss(d * d * 4.0f) * v)); }
    if (glints > 0.0f) { const float s = xsSpark(i, tt, glints, 3.0f, 101); if (s > 0.0f) col = color_add(col, hwColor(WHITE, s)); }
    SEGMENT.setPixelColor(i, col);
  }
}
static const char _data_FX_MODE_XMAS_TINSEL[] PROGMEM = "Christmas Tinsel Shimmer@Shim spd,Shim depth,Color spd,Glints,Wraps,Light sweep,Rnd order,Silver shine;C1,C2,C3;;1;sx=120,ix=170,c1=90,c2=90,c3=12,o1=1,o3=1,k0=FF0000,k1=00C000,k2=2060FF";
// AI: end

// AI: start
/*
 * Fun day effects: Deviled Egg Day (Nov 2), Saxophone Day (Nov 6) and Pickle Day (Nov 14).
 * Same tree geometry as the Halloween and Christmas effects (hwHeight, hwArc, hwBlob, xmTwinkle, ...):
 * pixel 0 is the bottom, "Tree wraps" (c3) is how many times the strand goes around the tree.
 * Previewed in a browser visualizer that uses the same math.
 */
// like xmOr, but also treats WLED's default orange as "not set" so green effects start out green
static inline uint32_t fdOr(uint32_t c, uint32_t fb) { return (c == BLACK || c == DEFAULT_COLOR) ? fb : c; }
// position around the trunk at height h, 0..1
static inline float fdAz(float h, float N) { return xmFrac(N * h); }
// radius of the tree at height h (in tree heights)
static inline float fdRad(float h) { return trRad(h); }
// value noise that wraps around every P cells in x (no seam around the trunk), 0..1
static float fdNoiseP(float x, float y, int32_t P) {
  const float xf0 = floorf(x), yf0 = floorf(y);
  int32_t xi = ((int32_t)xf0) % P; if (xi < 0) xi += P;
  const int32_t xj = (xi + 1) % P, yi = (int32_t)yf0;
  const float xf = x - xf0, yf = y - yf0;
  const float u = xf * xf * (3.0f - 2.0f * xf), v = yf * yf * (3.0f - 2.0f * yf);
  const float a = hwHash2(xi, yi), b = hwHash2(xj, yi), c = hwHash2(xi, yi + 1), d = hwHash2(xj, yi + 1);
  return a + (b - a) * u + (c - a) * v + (a - b - c + d) * u * v;
}
// distance on the tree surface (in tree heights) between pixel (h, its angle) and a point at height hc / angle ac
static inline float fdDist(uint16_t i, float h, float N, float hc, float ac) { const float dh = h - hc, da = hwArc(i, h, N, ac); return sqrtf(dh * dh + da * da); }

struct FdP { float h, a, vh, va, life, max; uint8_t k; };
struct FdClock { uint32_t last; float tt, ph; };

/*
 * Deviled Egg Platter: the tree becomes a platter stacked with deviled egg halves, rows of them all the
 * way up. Each has a glossy white, a piped star of yolk filling and a dusting of paprika. Rows turn in
 * opposite directions like a lazy susan; optional chives and a shimmer on the whites.
 */
void mode_egg_platter(void) {
  const uint16_t len = SEGLEN;
  if (len < 2 || !SEGENV.allocateData(sizeof(FdClock))) { mode_static(); return; }
  FdClock* st = reinterpret_cast<FdClock*>(SEGENV.data);
  if (SEGENV.call == 0) { memset(st, 0, sizeof(FdClock)); st->last = strip.now; }
  const float dts = hwFrame(st->last, st->tt), tt = st->tt;
  const float N = hwWraps();
  const uint32_t yolk = SEGCOLOR(0), white = xmOr(SEGCOLOR(1), 0xFFF0D0), pap = xmOr(SEGCOLOR(2), 0xFF2800);
  if (SEGMENT.check1) { st->ph += dts * SEGMENT.speed / 255.0f * 0.12f; if (st->ph > 1000.0f) st->ph -= 1000.0f; }
  const float M = 3.0f + SEGMENT.intensity / 255.0f * 9.0f;  // eggs around the bottom row
  const int R = 2 + (SEGMENT.custom1 * 5 + 127) / 255;       // rows of eggs
  const float papAmt = SEGMENT.custom2 / 255.0f;

  for (int i = 0; i < len; i++) {
    const float h = hwHeight(i, len);
    const float rowf = h * R;
    const int row = min((int)rowf, R - 1);
    const float fy = rowf - row, hc = (row + 0.5f) / R;
    const int Mr = max(1, (int)(M * (1.0f - hc) + 0.5f));
    const float u = xmFrac(hwPixAz(i, h, N) + st->ph * ((row & 1) ? -1.0f : 1.0f) + row * 0.37f) * Mr;
    const float fx = u - floorf(u);
    const float cw = HW_TAU * fdRad(h) / Mr, chh = 1.0f / R;   // cell size in tree heights
    const float ew = min(cw, chh * 1.6f) * 0.46f, eh = chh * 0.42f;
    const float ex = (fx - 0.5f) * cw / ew, ey = (fy - 0.5f) * chh / eh;
    const float r = sqrtf(ex * ex + ey * ey);
    uint32_t c = hwColor(white, 0.03f);  // the platter between the eggs
    if (r < 1.0f) {
      c = hwMix(c, hwColor(white, 0.45f + 0.15f * (1.0f - r * r)), hwSmooth((1.0f - r) / 0.15f));
      if (SEGMENT.check3) { const float g = xmTwinkle(i, tt, 0.7f, 41); if (g > 0.0f) c = color_add(c, hwColor(WHITE, g * 0.8f)); }
      const float ry = r / 0.6f;
      if (ry < 1.0f) {
        const float ang = atan2f(ey, ex);
        const float ridge = 0.62f + 0.38f * (0.5f + 0.5f * cos_approx(6.0f * ang + ry * 7.0f));  // piped star
        uint32_t y = hwColor(yolk, 0.95f * ridge);
        if (hwHash2(i, 17) < papAmt * 0.4f * (1.0f - ry * 0.5f)) y = hwMix(y, pap, 0.85f);
        if (SEGMENT.check2 && hwHash2(i, 29) < 0.07f) y = hwMix(y, 0x30C020, 0.8f);
        c = hwMix(c, y, hwSmooth((1.0f - ry) / 0.2f));
      }
    }
    SEGMENT.setPixelColor(i, c);
  }
}
static const char _data_FX_MODE_EGG_PLATTER[] PROGMEM = "Fun Day Deviled Egg Platter@Spin spd,Eggs around,Rows,Paprika,Wraps,Spin,Chives,Shim;Yolk,Egg white,Paprika;;1;sx=80,ix=110,c1=100,c2=120,c3=12,o1=1,o2=1,o3=1,k0=FFA000,k1=FFF0D0,k2=FF2800";

/*
 * Deviled Egg Piping: a piping bag swirls yolk filling up the strand from the bottom with flowing
 * star-tip ridges and a bright tip. Once the tree is full, paprika dusts over it, then it is "eaten"
 * (fades back to egg white) and piping starts again.
 */
struct FdPipe { uint32_t last; float tt, spin, fill, phT; uint8_t phase; };

void mode_egg_piping(void) {
  const uint16_t len = SEGLEN;
  if (len < 2 || !SEGENV.allocateData(sizeof(FdPipe))) { mode_static(); return; }
  FdPipe* st = reinterpret_cast<FdPipe*>(SEGENV.data);
  if (SEGENV.call == 0) { memset(st, 0, sizeof(FdPipe)); st->last = strip.now; }
  const float dts = hwFrame(st->last, st->tt), tt = st->tt;
  const uint32_t yolk = SEGCOLOR(0), white = xmOr(SEGCOLOR(1), 0xFFF0D0), pap = xmOr(SEGCOLOR(2), 0xFF2800);
  st->spin += dts * (0.5f + SEGMENT.speed / 255.0f * 6.0f); if (st->spin > 6283.0f) st->spin -= 6283.0f;
  const float fillTime = 4.0f + (255 - SEGMENT.intensity) / 255.0f * 16.0f;
  const float K = 0.12f + SEGMENT.custom1 / 255.0f * 0.5f;  // ridge frequency along the strand
  const float papAmt = SEGMENT.custom2 / 255.0f;

  st->phT += dts;
  if (st->phase == 0) { st->fill += dts / fillTime; if (st->fill >= 1.0f) { st->fill = 1.0f; st->phase = 1; st->phT = 0.0f; } }
  else if (st->phase == 1) { if (st->phT > 6.0f && SEGMENT.check1) { st->phase = 2; st->phT = 0.0f; } }
  else if (st->phT > 1.5f) { st->phase = 0; st->phT = 0.0f; st->fill = 0.0f; }

  const float F = st->fill * (len + 8);
  const float dust = (st->phase >= 1 && SEGMENT.check2) ? papAmt * 0.35f * hwClamp01(st->phase == 1 ? st->phT / 3.0f : 1.0f) : 0.0f;
  const float eaten = (st->phase == 2) ? hwSmooth(st->phT / 1.5f) : 0.0f;

  for (int i = 0; i < len; i++) {
    const float r = (float)trRank(i, len);  // fill order: real height when mapped, strand order otherwise
    uint32_t c = hwColor(white, 0.25f + 0.08f * hwNoise(i * 0.03f, tt * 0.3f));  // egg white waiting
    if (r < F) {
      const float ridge = 0.55f + 0.45f * (0.5f + 0.5f * sin_approx(i * K - st->spin));
      uint32_t y = hwColor(hwMix(yolk, white, 0.12f * ridge), ridge);
      if (SEGMENT.check3) { const float g = xmTwinkle(i, tt, 0.6f, 43); if (g > 0.0f) y = color_add(y, hwColor(WHITE, g * 0.7f)); }
      if (dust > 0.0f && hwHash2(i, 19) < dust) y = hwMix(y, pap, 0.9f);
      const float tip = F - r;
      if (st->phase == 0 && tip < 10.0f) y = color_add(y, hwColor(hwMix(yolk, WHITE, 0.6f), 1.0f - tip / 10.0f));
      c = hwMix(y, c, eaten);
    } else if (st->phase == 0 && r < F + 4.0f) {
      c = color_add(c, hwColor(yolk, 0.5f * (1.0f - (r - F) / 4.0f)));
    }
    SEGMENT.setPixelColor(i, c);
  }
}
static const char _data_FX_MODE_EGG_PIPING[] PROGMEM = "Fun Day Deviled Egg Piping@Swirl spd,Fill spd,Ridges,Paprika,,Rpt,Paprika dust,Gloss;Yolk,Egg white,Paprika;;1;sx=110,ix=140,c1=110,c2=140,o1=1,o2=1,o3=1,k0=FFA000,k1=FFF0D0,k2=FF2800";

/*
 * Deviled Egg Paprika Dust: the tree is one big deviled egg, a band of swirling yolk filling inside
 * egg white. Paprika flakes drift down from the top and settle into red specks that slowly fade;
 * optional chive flakes, "sneeze" gusts that blow a cloud of paprika sideways, and glints on the whites.
 */
struct FdDust { uint32_t last, nextGust; float tt, acc, decay, gust; uint8_t n; FdP p[60]; };

void mode_egg_paprika(void) {
  const uint16_t len = SEGLEN;
  if (len < 2 || !SEGENV.allocateData(sizeof(FdDust) + 2 * len)) { mode_static(); return; }
  FdDust* st = reinterpret_cast<FdDust*>(SEGENV.data);
  uint8_t* dust = SEGENV.data + sizeof(FdDust);
  uint8_t* kind = dust + len;
  if (SEGENV.call == 0) { memset(SEGENV.data, 0, sizeof(FdDust) + 2 * len); st->last = strip.now; st->nextGust = strip.now + 6000; }
  const float dts = hwFrame(st->last, st->tt), tt = st->tt;
  const float N = hwWraps();
  const uint32_t yolk = SEGCOLOR(0), pap = xmOr(SEGCOLOR(1), 0xFF2800), chive = xmOr(SEGCOLOR(2), 0x30B020);
  const uint32_t white = 0xFFF0D0;

  // sneeze gusts
  if (SEGMENT.check1 && strip.now >= st->nextGust) { st->gust = 1.5f; st->nextGust = strip.now + 8000 + hw_random16(6000); }
  if (st->gust > 0.0f) st->gust -= dts;
  const bool gusting = st->gust > 0.0f;
  // spawn flakes
  st->acc += dts * (2.0f + SEGMENT.intensity / 255.0f * 35.0f) * (gusting ? 6.0f : 1.0f);
  while (st->acc >= 1.0f) {
    st->acc -= 1.0f;
    if (st->n >= 60) { st->acc = 0.0f; break; }
    FdP& p = st->p[st->n++];
    p.h = 1.02f; p.a = hwRand() * HW_TAU;
    p.vh = -(0.06f + SEGMENT.speed / 255.0f * 0.3f) * (0.7f + 0.6f * hwRand());
    p.va = (hwRand() - 0.5f) * 0.6f;
    p.max = hwHeight(hw_random16(len), len);  // where it lands, even per pixel
    p.k = (SEGMENT.check2 && hw_random8() < 50) ? 1 : 0;
    p.life = 0.0f;
  }
  // settle decay
  st->decay += dts * (3.0f + (255 - SEGMENT.custom2) / 255.0f * 50.0f);
  const int dec = (int)st->decay; st->decay -= dec;
  if (dec > 0) for (int i = 0; i < len; i++) dust[i] = dust[i] > dec ? dust[i] - dec : 0;

  const float sw = 0.05f + SEGMENT.custom1 / 255.0f * 0.5f;
  for (int i = 0; i < len; i++) {
    const float h = hwHeight(i, len), az = hwPixAz(i, h, N);
    const float edgeN = fdNoiseP(az * 5.0f, tt * 0.1f, 5);
    const float lo = 0.12f + 0.06f * edgeN, hi = 0.80f + 0.06f * fdNoiseP(az * 5.0f + 2.5f, tt * 0.1f + 7.0f, 5);
    const float inY = hwSmooth((h - lo) / 0.04f) * hwSmooth((hi - h) / 0.04f);
    const float sv = fdNoiseP(az * 6.0f + tt * sw * 0.3f, h * 6.0f - tt * sw, 6);
    uint32_t c = hwMix(hwColor(white, 0.42f), hwColor(yolk, 0.6f + 0.4f * sv), inY);
    if (SEGMENT.check3 && inY < 0.5f) { const float g = xmTwinkle(i, tt, 0.6f, 47); if (g > 0.0f) c = color_add(c, hwColor(WHITE, g * 0.8f)); }
    if (dust[i]) c = hwMix(c, kind[i] ? chive : pap, dust[i] / 255.0f);
    SEGMENT.setPixelColor(i, c);
  }
  // falling flakes
  for (int j = 0; j < st->n; ) {
    FdP& p = st->p[j];
    p.h += p.vh * dts * (gusting ? 0.5f : 1.0f);
    p.a += (p.va + (gusting ? 2.5f : 0.0f) + 0.4f * sin_approx(tt * 2.0f + j)) * dts;
    if (p.h <= p.max) {
      const int idx = trSegMapped() ? trNearest(p.h, p.a, len) : (int)(hwIndexAt(p.h, len) + 0.5f);
      if (idx >= 0 && idx < len) { dust[idx] = min(255, dust[idx] + 200); kind[idx] = p.k; }
      st->p[j] = st->p[--st->n];
      continue;
    }
    hwBlob(len, N, p.h, p.a, 0.01f, 0.015f, p.k ? chive : pap, 0.9f);
    j++;
  }
}
static const char _data_FX_MODE_EGG_PAPRIKA[] PROGMEM = "Fun Day Deviled Egg Paprika Dust@Fall spd,Dust amt,Filling swirl,Settle time,Wraps,Sneeze gusts,Chives,Glints;Filling,Paprika,Chives;;1;sx=90,ix=120,c1=90,c2=170,c3=12,o1=1,o2=1,o3=1,k0=FFA000,k1=FF2800,k2=30B020";

/*
 * Deviled Egg Hatch: a smooth glowing egg shell covers the tree, golden cracks of light spread across it,
 * the shell falls away in pieces with a burst of sparkles to reveal a glowing, wobbling yolk, then the
 * shell grows back from the bottom and it starts over.
 */
struct FdHatch { uint32_t last; float tt, ct, oa; };

void mode_egg_hatch(void) {
  const uint16_t len = SEGLEN;
  if (len < 2 || !SEGENV.allocateData(sizeof(FdHatch))) { mode_static(); return; }
  FdHatch* st = reinterpret_cast<FdHatch*>(SEGENV.data);
  if (SEGENV.call == 0) { memset(st, 0, sizeof(FdHatch)); st->last = strip.now; st->oa = hwRand(); }
  const float dts = hwFrame(st->last, st->tt), tt = st->tt;
  const float N = hwWraps();
  const uint32_t yolk = SEGCOLOR(0), shell = xmOr(SEGCOLOR(1), 0xFFE8C8), crackC = xmOr(SEGCOLOR(2), 0xFFD060);
  st->ct += dts * (0.4f + SEGMENT.speed / 255.0f * 1.6f);
  if (!SEGMENT.check3 && st->ct > 13.0f) st->ct = 13.0f;          // no repeat: stay hatched
  if (st->ct >= 17.0f) { st->ct = 0.0f; st->oa = hwRand(); }
  const float ct = st->ct;
  const int32_t P = 3 + (SEGMENT.intensity * 6 + 127) / 255;      // crack cells around the tree
  const float V = P * 1.3f;
  const float w = 0.015f + SEGMENT.custom1 / 255.0f * 0.05f;
  const float glow = 0.3f + SEGMENT.custom2 / 255.0f * 0.9f;
  const float spread = hwClamp01((ct - 3.0f) / 4.0f) * 1.4f;      // how far the cracks have run
  const float burst = (ct > 7.0f && ct < 10.0f) ? 1.0f - (ct - 7.0f) / 3.0f : 0.0f;

  for (int i = 0; i < len; i++) {
    const float h = hwHeight(i, len), az = hwPixAz(i, h, N), a = hwPixAng(i, h, N);
    // yolk underneath
    float wob = SEGMENT.check2 ? 0.75f + 0.25f * sin_approx(h * 14.0f - ct * 3.0f + a / N * 2.0f) : 0.9f;
    uint32_t inside = hwColor(yolk, glow * wob);
    if (SEGMENT.check1 && burst > 0.0f) { const float g = xmTwinkle(i, tt * 2.0f, 4.0f * burst, 53); if (g > 0.0f) inside = color_add(inside, hwColor((i & 1) ? WHITE : yolk, g)); }
    // shell
    const float x = az * P, y = h * V;
    const float n1 = fdNoiseP(x, y, P), n2 = fdNoiseP(x * 2.0f + 0.5f, y * 2.0f + 3.0f, P * 2);
    const float line = max(1.0f - fabsf(n1 - 0.5f) / w, 1.0f - fabsf(n2 - 0.5f) / (w * 0.7f));
    const float reach = hwSmooth((spread - fdDist(i, h, N, 0.45f, st->oa * HW_TAU)) / 0.1f);
    const float crack = hwClamp01(line) * reach;
    const float drop = 7.0f + hwHash2((int32_t)floorf(x * 2.0f) % (P * 2), (int32_t)floorf(y * 2.0f)) * 2.2f;  // when this piece falls
    float shellOn = ct < drop ? 1.0f : 0.0f;
    if (ct >= 15.0f) shellOn = hwSmooth(((ct - 15.0f) / 2.0f * 1.15f - h) / 0.08f);  // grows back from the bottom
    uint32_t c = inside;
    if (shellOn > 0.0f) {
      uint32_t s = hwColor(shell, 0.45f + 0.06f * sin_approx(tt * 1.5f) + 0.05f * hwHash2(i, 61));
      if (crack > 0.0f && ct < 15.0f) s = hwMix(s, hwColor(crackC, 0.8f + 0.6f * glow), crack);
      c = hwMix(inside, s, shellOn);
    }
    SEGMENT.setPixelColor(i, c);
  }
}
static const char _data_FX_MODE_EGG_HATCH[] PROGMEM = "Fun Day Deviled Egg Hatch@Spd,Cracks,Crack wd,Yolk glow,Wraps,Sprk burst,Wobble,Rpt;Yolk,Shell,Crack light;;1;sx=90,ix=110,c1=100,c2=150,c3=12,o1=1,o2=1,o3=1,k0=FFA000,k1=FFE8C8,k2=FFD060";

/*
 * Saxophone Brass Shine: the tree is a gleaming brass horn. A specular highlight sweeps around it,
 * fine engraving shimmers, pearl key pads open and close to a beat, the bell at the bottom glows
 * with each note, and glints flash on the brass.
 */
void mode_sax_brass(void) {
  const uint16_t len = SEGLEN;
  if (len < 2 || !SEGENV.allocateData(sizeof(FdClock))) { mode_static(); return; }
  FdClock* st = reinterpret_cast<FdClock*>(SEGENV.data);
  if (SEGENV.call == 0) { memset(st, 0, sizeof(FdClock)); st->last = strip.now; }
  const float dts = hwFrame(st->last, st->tt), tt = st->tt;
  const float N = hwWraps();
  const uint32_t brass = SEGCOLOR(0), shine = xmOr(SEGCOLOR(1), 0xFFF0C0), pad = xmOr(SEGCOLOR(2), 0xE8E8FF);
  const float sp = 0.1f + SEGMENT.speed / 255.0f * 0.6f;
  st->ph += dts * sp * (SEGMENT.check3 ? -1.0f : 1.0f); if (st->ph > 1000.0f) st->ph -= 1000.0f; if (st->ph < -1000.0f) st->ph += 1000.0f;
  const float bps = 1.0f + SEGMENT.speed / 255.0f * 2.0f;
  const float beat = tt * bps, bf = xmFrac(beat);
  const float pulse = expf(-bf * 5.0f);
  const float eng = SEGMENT.custom1 / 255.0f, bell = SEGMENT.custom2 / 255.0f;

  for (int i = 0; i < len; i++) {
    const float h = hwHeight(i, len), az = hwPixAz(i, h, N);
    uint32_t c = hwColor(brass, 0.42f + 0.12f * hwNoise(i * 0.02f, 0.0f));
    if (eng > 0.0f) {
      const float n = fdNoiseP(az * 12.0f, h * 14.0f, 12);
      const float l = hwSmooth(1.0f - fabsf(n - 0.5f) / 0.05f) * eng;
      c = hwMix(c, shine, 0.35f * l);
    }
    const float d1 = hwAngDiff(HW_TAU * (az + h * 0.25f), HW_TAU * st->ph) / 0.45f;
    const float d2 = hwAngDiff(HW_TAU * (az + h * 0.25f), HW_TAU * (st->ph + 0.5f)) / 0.25f;
    c = color_add(c, hwColor(shine, 0.9f * hwGauss(d1 * d1) + 0.35f * hwGauss(d2 * d2)));
    if (h < 0.22f) { const float b = (1.0f - h / 0.22f); c = color_add(c, hwColor(brass, bell * b * b * (0.4f + 0.8f * pulse))); }
    if (SEGMENT.check2) { const float g = xmTwinkle(i, tt, 0.8f, 67); if (g > 0.0f) c = color_add(c, hwColor(shine, g)); }
    SEGMENT.setPixelColor(i, c);
  }
  // key pads up the front of the horn
  const int K = 2 + (SEGMENT.intensity * 8 + 127) / 255;
  const int bi = (int)beat;
  for (int k = 0; k < K; k++) {
    const float hk = 0.2f + 0.65f * k / (float)max(1, K - 1);
    const bool down = SEGMENT.check1 && hwHash2(k, bi) > 0.55f;
    const float ak = 0.6f * sin_approx(k * 1.7f);  // keys sit on either side of the front
    if (down) hwBlob(len, N, hk, ak, 0.018f, 0.03f, brass, 0.4f + 0.6f * pulse);
    else      hwBlob(len, N, hk, ak, 0.018f, 0.03f, pad, 0.75f);
  }
}
static const char _data_FX_MODE_SAX_BRASS[] PROGMEM = "Fun Day Saxophone Brass Shine@Shine spd,Keys,Engraving,Bell glow,Wraps,Key presses,Glints,Rev;Brass,Shine,Key pads;;1;sx=90,ix=140,c1=110,c2=150,c3=12,o1=1,o2=1,k0=FFA000,k1=FFF0C0,k2=E8E8FF";

/*
 * Saxophone Sound Waves: notes blow out of the bell at the bottom on a swinging jazz rhythm. Each note
 * is a wobbly ring of color that rolls up the tree and fades; accents are brighter and wider,
 * and a shimmer of sparkles trails behind each wave.
 */
struct FdRing { float h, amp, w; uint8_t k; };
struct FdWaves { uint32_t last; float tt, bt; uint8_t step, n, lastK; FdRing r[16]; };

void mode_sax_waves(void) {
  const uint16_t len = SEGLEN;
  if (len < 2 || !SEGENV.allocateData(sizeof(FdWaves))) { mode_static(); return; }
  FdWaves* st = reinterpret_cast<FdWaves*>(SEGENV.data);
  if (SEGENV.call == 0) { memset(st, 0, sizeof(FdWaves)); st->last = strip.now; }
  const float dts = hwFrame(st->last, st->tt), tt = st->tt;
  const float N = hwWraps();
  const uint32_t c[3] = { SEGCOLOR(0), xmOr(SEGCOLOR(1), 0x8020FF), xmOr(SEGCOLOR(2), 0x0070FF) };
  const float bps = 1.0f + SEGMENT.speed / 255.0f * 2.5f;
  const float stepLen = (SEGMENT.check1 ? ((st->step & 1) ? 1.0f / 3.0f : 2.0f / 3.0f) : 0.5f) / bps;  // swing 8ths
  st->bt += dts;
  if (st->bt >= stepLen) {
    st->bt -= stepLen; st->step++;
    const bool down = !(st->step & 1);
    if (hw_random8() < 70 + SEGMENT.intensity * 180 / 255 && st->n < 16) {
      FdRing& r = st->r[st->n++];
      r.h = 0.0f;
      r.amp = (down ? 1.0f : 0.7f) * (0.8f + 0.2f * hwRand());
      r.w = (0.02f + SEGMENT.custom1 / 255.0f * 0.08f) * (down ? 1.2f : 0.9f);
      uint8_t k = hw_random8(2); if (k >= st->lastK) k++; r.k = st->lastK = k;
    }
  }
  const float vel = 0.3f + bps * 0.12f;
  for (int j = 0; j < st->n; ) {
    st->r[j].h += dts * vel; st->r[j].amp *= expf(-dts * 0.7f);
    if (st->r[j].h > 1.25f) { st->r[j] = st->r[--st->n]; continue; }
    j++;
  }
  const float bg = SEGMENT.custom2 / 255.0f * 0.2f;
  for (int i = 0; i < len; i++) {
    const float h = hwHeight(i, len), az = hwPixAz(i, h, N);
    const float hp = SEGMENT.check3 ? 1.0f - h : h;  // distance from the bell
    uint32_t col = hwColor(hwMix(c[1], c[2], fdNoiseP(az * 4.0f, h * 3.0f + tt * 0.2f, 4)), bg);
    for (int j = 0; j < st->n; j++) {
      const FdRing& r = st->r[j];
      const float hr = r.h + 0.02f * sin_approx(3.0f * az * HW_TAU + tt * 4.0f + j * 1.3f);
      const float d = (hp - hr) / r.w;
      const float v = hwGauss(d * d) * r.amp;
      if (v > 0.004f) col = color_add(col, hwColor(c[r.k], v));
      if (SEGMENT.check2 && hp < hr && hp > hr - 0.18f) {
        const float g = xmTwinkle(i, tt * 1.5f, 1.5f * r.amp, 71 + j);
        if (g > 0.0f) col = color_add(col, hwColor(hwMix(c[r.k], WHITE, 0.5f), g * r.amp));
      }
    }
    SEGMENT.setPixelColor(i, col);
  }
}
static const char _data_FX_MODE_SAX_WAVES[] PROGMEM = "Fun Day Saxophone Sound Waves@Tempo,Busy,Wave wd,Bg,Wraps,Swing,Sprk trail,From top;Wave 1,Wave 2,Wave 3;;1;sx=90,ix=140,c1=110,c2=90,c3=12,o1=1,o2=1,k0=FFA000,k1=8020FF,k2=0070FF";

/*
 * Saxophone Jazz Club: a smoky late-night club. Slow purple and blue smoke curls up the tree,
 * a warm spotlight drifts around and lights up the smoke it passes through, brass glints flash in
 * the light, and now and then the room breaks into applause sparkles.
 */
struct FdClub { uint32_t last, nextClap; float tt, ph, clap; };

void mode_sax_club(void) {
  const uint16_t len = SEGLEN;
  if (len < 2 || !SEGENV.allocateData(sizeof(FdClub))) { mode_static(); return; }
  FdClub* st = reinterpret_cast<FdClub*>(SEGENV.data);
  if (SEGENV.call == 0) { memset(st, 0, sizeof(FdClub)); st->last = strip.now; st->nextClap = strip.now + 12000; }
  const float dts = hwFrame(st->last, st->tt), tt = st->tt;
  const float N = hwWraps();
  const uint32_t spot = SEGCOLOR(0), s1 = xmOr(SEGCOLOR(1), 0x6010C0), s2 = xmOr(SEGCOLOR(2), 0x0030C0);
  const float sp = 0.3f + SEGMENT.speed / 255.0f * 2.0f;
  if (SEGMENT.check1) { st->ph += dts * 0.06f * sp; if (st->ph > 1000.0f) st->ph -= 1000.0f; }
  if (SEGMENT.check3 && strip.now >= st->nextClap) { st->clap = 3.0f; st->nextClap = strip.now + 14000 + hw_random16(10000); }
  if (st->clap > 0.0f) st->clap -= dts;
  const float clapAmt = st->clap > 0.0f ? 3.0f * sin_approx(st->clap / 3.0f * 3.14159f) : 0.0f;
  const float R = 0.08f + SEGMENT.intensity / 255.0f * 0.2f;
  const float dens = SEGMENT.custom1 / 255.0f, haze = 0.15f + SEGMENT.custom2 / 255.0f * 0.85f;
  const float hc = 0.45f + 0.12f * sin_approx(tt * 0.21f), ac = HW_TAU * (st->ph + 0.08f * sin_approx(tt * 0.33f));

  for (int i = 0; i < len; i++) {
    const float h = hwHeight(i, len), az = hwPixAz(i, h, N);
    const float n1 = fdNoiseP(az * 5.0f + tt * 0.05f * sp, h * 4.0f - tt * 0.12f * sp, 5);
    const float n2 = fdNoiseP(az * 9.0f - tt * 0.07f * sp + 3.1f, h * 7.0f - tt * 0.2f * sp, 9);
    const float smoke = hwSmooth(((n1 * 0.65f + n2 * 0.35f) - (0.75f - dens * 0.6f)) * 3.0f);
    uint32_t col = hwColor(hwMix(s1, s2, n2), haze * (0.12f + 0.4f * smoke) * (1.0f - 0.4f * h));
    const float d = fdDist(i, h, N, hc, ac) / R;
    const float L = hwGauss(d * d * 1.5f);
    if (L > 0.003f) {
      col = color_add(col, hwColor(spot, L * (0.25f + 0.75f * smoke)));
      if (SEGMENT.check2) { const float g = xmTwinkle(i, tt, 2.0f * L, 73); if (g > 0.0f) col = color_add(col, hwColor(hwMix(spot, WHITE, 0.6f), g)); }
    }
    if (clapAmt > 0.0f) { const float g = xmTwinkle(i, tt * 2.5f, clapAmt, 79); if (g > 0.0f) col = color_add(col, hwColor(WHITE, g)); }
    SEGMENT.setPixelColor(i, col);
  }
}
static const char _data_FX_MODE_SAX_CLUB[] PROGMEM = "Fun Day Saxophone Jazz Club@Smoke drift,Spot size,Smoke dens,Haze,Wraps,Spot moves,Brass glints,Applause;Spot,Smoke 1,Smoke 2;;1;sx=70,ix=120,c1=150,c2=130,c3=12,o1=1,o2=1,o3=1,k0=FFA000,k1=6010C0,k2=0030C0";

/*
 * Saxophone Solo Riff: a sax solo drawn on the tree. A bright note bobs up and down a pentatonic scale
 * (low notes low on the tree, high notes high) while it circles the trunk, leaving the melody behind it
 * as a glowing line like a staff wrapped around the tree. Held notes get vibrato.
 */
struct FdRiff { uint32_t last; float tt, noteT, noteDur, cur, head, sampT; int8_t idx; uint8_t wp, rest, step; float hist[80]; };

void mode_sax_riff(void) {
  const uint16_t len = SEGLEN;
  if (len < 2 || !SEGENV.allocateData(sizeof(FdRiff))) { mode_static(); return; }
  FdRiff* st = reinterpret_cast<FdRiff*>(SEGENV.data);
  if (SEGENV.call == 0) {
    memset(st, 0, sizeof(FdRiff)); st->last = strip.now; st->idx = 4; st->cur = 0.08f + 4 / 9.0f * 0.84f;
    for (int k = 0; k < 80; k++) st->hist[k] = -1.0f;
  }
  const float dts = hwFrame(st->last, st->tt), tt = st->tt;
  const float N = hwWraps();
  const uint32_t c[3] = { SEGCOLOR(0), xmOr(SEGCOLOR(1), 0xFF3080), xmOr(SEGCOLOR(2), 0x30A0FF) };
  const float bps = 1.2f + SEGMENT.speed / 255.0f * 2.5f;

  st->noteT += dts;
  if (st->noteT >= st->noteDur) {
    st->noteT = 0.0f; st->step++;
    static const float durs[8] = { 0.5f, 0.5f, 0.5f, 1.0f, 1.0f, 1.5f, 2.0f, 3.0f };
    float beats = durs[hw_random8(8)];
    if (beats == 0.5f) beats = (st->step & 1) ? 1.0f / 3.0f : 2.0f / 3.0f;  // swing the 8ths
    st->noteDur = beats / bps;
    st->rest = hw_random8() < 28;
    int8_t s = (int8_t)hw_random8(5) - 2; if (s == 0) s = 1;
    if (hw_random8() < 30) s *= 2;
    st->idx += s; if (st->idx < 0) st->idx = -st->idx; if (st->idx > 9) st->idx = 18 - st->idx;
  }
  const float target = 0.08f + st->idx / 9.0f * 0.84f;
  st->cur += (target - st->cur) * min(1.0f, dts * 25.0f);
  float vib = 0.0f;
  if (SEGMENT.check1 && st->noteDur > 0.5f && st->noteT > 0.3f) vib = 0.012f * sin_approx(tt * 32.0f);
  st->head += dts * (0.12f + bps * 0.03f); if (st->head > 1000.0f) st->head -= 1000.0f;
  st->sampT += dts;
  while (st->sampT >= 0.05f) { st->sampT -= 0.05f; st->hist[st->wp] = st->rest ? -1.0f : st->cur + vib; st->wp = (st->wp + 1) % 80; }

  const float D = 1.0f + SEGMENT.intensity / 255.0f * 3.0f;   // seconds of melody per trip around the tree
  const float th = 0.012f + SEGMENT.custom1 / 255.0f * 0.04f;
  const float staff = SEGMENT.custom2 / 255.0f;
  const float hd = xmFrac(st->head);
  for (int i = 0; i < len; i++) {
    const float h = hwHeight(i, len), az = hwPixAz(i, h, N);
    uint32_t col = hwColor(hwMix(c[2], 0x300050, 0.5f), 0.04f + 0.12f * staff * (1.0f - 0.5f * h));  // dim stage glow
    if (SEGMENT.check2 && staff > 0.0f) {
      for (int l = 0; l < 5; l++) { const float dl = (h - (0.2f + l * 0.15f)) / 0.007f; col = color_add(col, hwColor(0x6070A0, 0.3f * staff * hwGauss(dl * dl))); }
    }
    const float lag = xmFrac(hd - az);
    const int s = (int)(lag * D / 0.05f);
    if (s < 79) {
      const float hv = st->hist[(st->wp + 159 - s) % 80];
      if (hv >= 0.0f) {
        const float d = (h - hv) / th;
        const float v = hwGauss(d * d) * (1.0f - lag * 0.85f);
        if (v > 0.004f) {
          const float p = hwClamp01((hv - 0.08f) / 0.84f);
          const uint32_t pc = p < 0.5f ? hwMix(c[0], c[1], p * 2.0f) : hwMix(c[1], c[2], p * 2.0f - 1.0f);
          col = color_add(col, hwColor(pc, v));
        }
      }
      if (SEGMENT.check3 && lag < 0.12f && fabsf(h - st->cur) < 0.1f && !st->rest) {
        const float g = xmTwinkle(i, tt * 2.0f, 3.0f, 83); if (g > 0.0f) col = color_add(col, hwColor(WHITE, g));
      }
    }
    SEGMENT.setPixelColor(i, col);
  }
  if (!st->rest) hwBlob(len, N, st->cur + vib, hd * HW_TAU, th * 1.3f, 0.03f, hwMix(c[0], WHITE, 0.5f), 1.0f);
}
static const char _data_FX_MODE_SAX_RIFF[] PROGMEM = "Fun Day Saxophone Solo Riff@Tempo,Trail len,Line thick,Bg,Wraps,Vibrato,Staff lines,Note sprks;Low notes,Mid notes,High notes;;1;sx=90,ix=140,c1=120,c2=120,c3=12,o1=1,o2=1,o3=1,k0=FFA000,k1=FF3080,k2=30A0FF";

/*
 * Pickle Jar Fizz: the tree is a jar of pickles in swirling brine. Fizzy bubbles rise and pop into
 * green and white sparks, dill flecks drift, the whole jar twinkles with green and white sparkles,
 * and every so often the jar gets shaken into a fizzy sparkle frenzy.
 */
struct FdFizz { uint32_t last, nextShake; float tt, acc, shake; uint8_t nb, ns; FdP b[50]; FdP s[60]; };

void mode_pickle_fizz(void) {
  const uint16_t len = SEGLEN;
  if (len < 2 || !SEGENV.allocateData(sizeof(FdFizz))) { mode_static(); return; }
  FdFizz* st = reinterpret_cast<FdFizz*>(SEGENV.data);
  if (SEGENV.call == 0) { memset(st, 0, sizeof(FdFizz)); st->last = strip.now; st->nextShake = strip.now + 10000; }
  const float dts = hwFrame(st->last, st->tt), tt = st->tt;
  const float N = hwWraps();
  const uint32_t pick = fdOr(SEGCOLOR(0), 0x20B020), brine = xmOr(SEGCOLOR(1), 0x90C818), spark = xmOr(SEGCOLOR(2), WHITE);
  const uint32_t lime = hwMix(pick, 0x80FF40, 0.5f);
  if (SEGMENT.check3 && strip.now >= st->nextShake) { st->shake = 2.5f; st->nextShake = strip.now + 12000 + hw_random16(8000); }
  if (st->shake > 0.0f) st->shake -= dts;
  const float sh = st->shake > 0.0f ? sin_approx(st->shake / 2.5f * 3.14159f) : 0.0f;
  const float sp = 0.3f + SEGMENT.speed / 255.0f * 1.5f;

  st->acc += dts * (3.0f + SEGMENT.intensity / 255.0f * 30.0f) * (1.0f + 4.0f * sh);
  while (st->acc >= 1.0f) {
    st->acc -= 1.0f;
    if (st->nb >= 50) { st->acc = 0.0f; break; }
    FdP& b = st->b[st->nb++];
    b.h = 0.0f; b.a = hwRand() * HW_TAU; b.vh = (0.08f + SEGMENT.speed / 255.0f * 0.35f) * (0.6f + 0.8f * hwRand());
    b.va = 0.0f; b.max = 0.75f + 0.27f * hwRand(); b.life = hwRand() * 6.0f;
  }
  const float sw = SEGMENT.custom1 / 255.0f;
  const float amt = SEGMENT.custom2 / 255.0f * 2.0f * (1.0f + 2.0f * sh);
  for (int i = 0; i < len; i++) {
    const float h = hwHeight(i, len), az = hwPixAz(i, h, N);
    const float n = fdNoiseP(az * 4.0f + tt * 0.03f, h * 3.0f - tt * (0.04f + 0.2f * sw) * sp, 4);
    uint32_t col = hwColor(hwMix(pick, brine, n * 0.6f), 0.22f + 0.18f * n);
    if (SEGMENT.check2 && fdNoiseP(az * 30.0f, h * 30.0f - tt * 0.15f, 30) > 0.82f) col = hwMix(col, 0x204000, 0.8f);
    float g = xmTwinkle(i, tt * sp, amt, 13); if (g > 0.0f) col = color_add(col, hwColor(lime, 1.2f * g));
    g = xmTwinkle(i, tt * sp * 1.2f, amt * 0.8f, 31); if (g > 0.0f) col = color_add(col, hwColor(spark, g));
    SEGMENT.setPixelColor(i, col);
  }
  for (int j = 0; j < st->nb; ) {
    FdP& b = st->b[j];
    b.h += b.vh * dts * (1.0f + sh); b.life += dts;
    const float a = b.a + 0.3f * sin_approx(b.life * 4.0f);
    if (b.h >= b.max) {
      if (SEGMENT.check1) for (int k = 0; k < 5 && st->ns < 60; k++) {
        FdP& s = st->s[st->ns++];
        const float th = hwRand() * HW_TAU, v = 0.05f + 0.08f * hwRand();
        s.h = b.h; s.a = a; s.vh = v * cos_approx(th); s.va = v * sin_approx(th) / fdRad(b.h); s.life = 0.0f; s.max = 0.4f + 0.4f * hwRand(); s.k = k & 1;
      }
      st->b[j] = st->b[--st->nb]; continue;
    }
    hwBlob(len, N, b.h, a, 0.02f, 0.03f, pick, 0.35f);
    hwBlob(len, N, b.h, a, 0.009f, 0.012f, spark, 0.9f);
    j++;
  }
  for (int j = 0; j < st->ns; ) {
    FdP& s = st->s[j];
    s.life += dts; if (s.life >= s.max) { st->s[j] = st->s[--st->ns]; continue; }
    s.h += s.vh * dts; s.a += s.va * dts;
    hwBlob(len, N, s.h, s.a, 0.008f, 0.012f, s.k ? spark : lime, 1.2f * (1.0f - s.life / s.max));
    j++;
  }
}
static const char _data_FX_MODE_PICKLE_FIZZ[] PROGMEM = "Fun Day Pickle Jar Fizz@Fizz spd,Bubbles,Brine swirl,Sprks,Wraps,Pop sparks,Dill,Shake;Pickle,Brine,Sprk;;1;sx=100,ix=130,c1=110,c2=170,c3=12,o1=1,o2=1,o3=1,k0=20B020,k1=90C818,k2=FFFFFF";

/*
 * Pickle Big Dill: the whole tree is one giant pickle. Dark green ridged skin, lighter bumps that
 * glisten with white sparkles, juicy green and white sparkles everywhere, and every so often a CRUNCH:
 * a bite flashes open showing pale pickle inside and a spray of sparkles rings out from it.
 */
struct FdDill { uint32_t last, nextCrunch; float tt, ph, ct, ch, ca; };

void mode_pickle_dill(void) {
  const uint16_t len = SEGLEN;
  if (len < 2 || !SEGENV.allocateData(sizeof(FdDill))) { mode_static(); return; }
  FdDill* st = reinterpret_cast<FdDill*>(SEGENV.data);
  if (SEGENV.call == 0) { memset(st, 0, sizeof(FdDill)); st->last = strip.now; st->ct = 99.0f; st->nextCrunch = strip.now + 5000; }
  const float dts = hwFrame(st->last, st->tt), tt = st->tt;
  const float N = hwWraps();
  const uint32_t skin = fdOr(SEGCOLOR(0), 0x188018), bump = xmOr(SEGCOLOR(1), 0x70D030), spark = xmOr(SEGCOLOR(2), WHITE);
  const uint32_t lime = hwMix(skin, 0x80FF40, 0.6f);
  if (SEGMENT.check1) { st->ph += dts * SEGMENT.speed / 255.0f * 0.1f; if (st->ph > 1000.0f) st->ph -= 1000.0f; }
  if (SEGMENT.check3 && strip.now >= st->nextCrunch) {
    st->ct = 0.0f; st->ch = 0.2f + 0.6f * hwRand(); st->ca = hwRand() * HW_TAU; st->nextCrunch = strip.now + 8000 + hw_random16(6000);
  }
  st->ct += dts;
  const int Mb = 8 + (SEGMENT.intensity * 24 + 127) / 255;   // bumps around
  const float Vb = 8.0f + SEGMENT.intensity / 255.0f * 16.0f;
  const float Rg = (float)(5 + (SEGMENT.custom1 * 14 + 127) / 255);
  const float glis = SEGMENT.custom2 / 255.0f;

  for (int i = 0; i < len; i++) {
    const float h = hwHeight(i, len), az = hwPixAz(i, h, N), azr = xmFrac(az + st->ph);
    const float rid = 0.5f + 0.5f * cos_approx(HW_TAU * azr * Rg);
    const float mot = fdNoiseP(azr * 6.0f, h * 5.0f, 6);
    uint32_t col = hwColor(hwMix(0x0A4010, skin, 0.4f + 0.6f * mot), 0.35f + 0.25f * rid);
    // bumps
    const float u = azr * Mb, v = h * Vb;
    const int iu = ((int)floorf(u)) % Mb, iv = (int)floorf(v);
    if (hwHash2(iu, iv + 500) > 0.4f) {
      const float cx = 0.3f + 0.4f * hwHash2(iu, iv + 900), cy = 0.3f + 0.4f * hwHash2(iu + 77, iv);
      const float dx = (u - floorf(u) - cx), dy = (v - floorf(v) - cy) * 1.4f;
      const float r = sqrtf(dx * dx + dy * dy) / 0.32f;
      if (r < 1.0f) {
        col = hwMix(col, hwColor(bump, 0.75f), hwSmooth((1.0f - r) / 0.4f));
        if (glis > 0.0f && r < 0.5f) { const float g = xmTwinkle(iu * 131 + iv, tt * (0.5f + glis), 2.0f * glis, 7); if (g > 0.0f) col = color_add(col, hwColor(spark, g)); }
      }
    }
    if (SEGMENT.check2) {
      float g = xmTwinkle(i, tt, 1.3f, 89); if (g > 0.0f) col = color_add(col, hwColor(lime, 1.2f * g));
      g = xmTwinkle(i, tt * 1.3f, 1.1f, 97); if (g > 0.0f) col = color_add(col, hwColor(spark, g));
    }
    // crunch
    if (st->ct < 4.0f) {
      const float d = fdDist(i, h, N, st->ch, st->ca);
      const float bite = hwSmooth((0.09f - d) / 0.02f) * (1.0f - hwSmooth((st->ct - 2.5f) / 1.5f));
      if (bite > 0.0f) {
        uint32_t flesh = hwColor(0xD8F0A0, 0.6f);
        if (hwHash2(i, 101) > 0.8f) flesh = hwColor(0xFFFFE0, 0.9f);  // seeds
        col = hwMix(col, flesh, bite);
      }
      const float rr = st->ct * 0.5f, ring = fabsf(d - rr);
      if (ring < 0.07f && st->ct < 1.8f) {
        const float g = xmTwinkle(i, tt * 3.0f, 6.0f, 103);
        if (g > 0.0f) col = color_add(col, hwColor((i & 1) ? spark : lime, g * (1.0f - st->ct / 1.8f) * 1.5f));
      }
    }
    SEGMENT.setPixelColor(i, col);
  }
}
static const char _data_FX_MODE_PICKLE_DILL[] PROGMEM = "Fun Day Pickle Big Dill@Turn spd,Bumps,Ridges,Glisten,Wraps,Turn,Juicy sprks,Crunch;Skin,Bumps,Sprk;;1;sx=60,ix=120,c1=100,c2=170,c3=12,o1=1,o2=1,o3=1,k0=188018,k1=70D030,k2=FFFFFF";

/*
 * Pickle Sparkle Storm: pure green and white glitter. Dense twinkles fill the tree in spiraling waves,
 * glitter rains down from the top, and every few seconds the whole tree flashes in a white-out of sparkles.
 */
struct FdStorm { uint32_t last, nextFlash; float tt, acc, flash; uint8_t n; FdP f[90]; };

void mode_pickle_storm(void) {
  const uint16_t len = SEGLEN;
  if (len < 2 || !SEGENV.allocateData(sizeof(FdStorm))) { mode_static(); return; }
  FdStorm* st = reinterpret_cast<FdStorm*>(SEGENV.data);
  if (SEGENV.call == 0) { memset(st, 0, sizeof(FdStorm)); st->last = strip.now; st->nextFlash = strip.now + 6000; }
  const float dts = hwFrame(st->last, st->tt), tt = st->tt;
  const float N = hwWraps();
  const uint32_t green = fdOr(SEGCOLOR(0), 0x30FF30), white = xmOr(SEGCOLOR(1), WHITE), base = xmOr(SEGCOLOR(2), 0x00380A);
  const float sp = 0.4f + SEGMENT.speed / 255.0f * 2.0f;
  if (SEGMENT.check3 && strip.now >= st->nextFlash) { st->flash = 0.8f; st->nextFlash = strip.now + 6000 + hw_random16(7000); }
  if (st->flash > 0.0f) st->flash -= dts;
  const float fl = st->flash > 0.0f ? st->flash / 0.8f : 0.0f;
  const float dens = 0.3f + SEGMENT.intensity / 255.0f * 3.5f;
  const float baseK = SEGMENT.custom2 / 255.0f * 0.5f;

  if (SEGMENT.check2) {
    st->acc += dts * (10.0f + SEGMENT.intensity / 255.0f * 50.0f);
    while (st->acc >= 1.0f) {
      st->acc -= 1.0f;
      if (st->n >= 90) { st->acc = 0.0f; break; }
      FdP& p = st->f[st->n++];
      p.h = 1.02f; p.a = hwRand() * HW_TAU; p.vh = -(0.15f + SEGMENT.custom1 / 255.0f * 0.6f) * (0.7f + 0.6f * hwRand());
      p.va = (hwRand() - 0.5f) * 0.8f; p.life = hwRand() * 6.0f; p.k = hw_random8() & 1;
    }
  }
  for (int i = 0; i < len; i++) {
    const float h = hwHeight(i, len), az = hwPixAz(i, h, N);
    uint32_t col = hwColor(base, baseK * (0.6f + 0.4f * fdNoiseP(az * 4.0f, h * 4.0f + tt * 0.2f, 4)));
    float d = dens;
    if (SEGMENT.check1) d *= 0.3f + 0.7f * (0.5f + 0.5f * sin_approx(HW_TAU * (h * 2.0f - tt * 0.2f * sp + az)));
    d += fl * 6.0f;
    float g = xmTwinkle(i, tt * sp, d, 11); if (g > 0.0f) col = color_add(col, hwColor(green, g));
    g = xmTwinkle(i, tt * sp * 1.3f, d * (0.8f + fl), 23); if (g > 0.0f) col = color_add(col, hwColor(white, g));
    if (fl > 0.0f) col = color_add(col, hwColor(green, 0.25f * fl));
    SEGMENT.setPixelColor(i, col);
  }
  for (int j = 0; j < st->n; ) {
    FdP& p = st->f[j];
    p.h += p.vh * dts; p.a += p.va * dts; p.life += dts;
    if (p.h < -0.02f) { st->f[j] = st->f[--st->n]; continue; }
    hwBlob(len, N, p.h, p.a, 0.008f, 0.012f, p.k ? white : green, 0.6f + 0.6f * fabsf(sin_approx(p.life * 9.0f)));
    j++;
  }
}
static const char _data_FX_MODE_PICKLE_STORM[] PROGMEM = "Fun Day Pickle Sparkle Storm@Twnk spd,Dens,Glit fall spd,Base glow,Wraps,Dens waves,Falling glit,White flash;Green sprk,White sprk,Base;;1;sx=110,ix=150,c1=110,c2=130,c3=12,o1=1,o2=1,o3=1,k0=30FF30,k1=FFFFFF,k2=00380A";

/*
 * Pickle Hunt: the old tradition of hiding a pickle ornament in the tree. A glowing pickle peeks out
 * somewhere in the dark green tree while a searchlight hunts for it. When the light finds it, it
 * explodes into a fountain of green and white sparkles, the tree flashes, and the pickle hides again.
 */
struct FdHunt { uint32_t last; float tt, sa, hideT, foundT, ph, pa; uint8_t state, n; FdP p[80]; };

void mode_pickle_hunt(void) {
  const uint16_t len = SEGLEN;
  if (len < 2 || !SEGENV.allocateData(sizeof(FdHunt))) { mode_static(); return; }
  FdHunt* st = reinterpret_cast<FdHunt*>(SEGENV.data);
  if (SEGENV.call == 0) { memset(st, 0, sizeof(FdHunt)); st->last = strip.now; st->ph = 0.5f; st->pa = 1.0f; }
  const float dts = hwFrame(st->last, st->tt), tt = st->tt;
  const float N = hwWraps();
  const uint32_t pick = fdOr(SEGCOLOR(0), 0x70FF20), tree = xmOr(SEGCOLOR(1), 0x004418), spark = xmOr(SEGCOLOR(2), WHITE);
  const float sp = 0.4f + SEGMENT.speed / 255.0f * 1.6f;
  const float hideMin = 3.0f + SEGMENT.intensity / 255.0f * 15.0f;
  const float sz = 0.6f + SEGMENT.custom1 / 255.0f * 1.2f;
  st->sa += dts * 0.15f * sp; if (st->sa > 1000.0f) st->sa -= 1000.0f;
  const float sh = 0.5f + 0.38f * sin_approx(tt * 0.37f * sp);
  const float saA = HW_TAU * st->sa;

  if (st->state == 0) {
    st->hideT += dts;
    bool found = false;
    if (st->hideT > hideMin) {
      if (!SEGMENT.check1) found = true;
      else { const float dh = sh - st->ph, da = fabsf(hwAngDiff(saA, st->pa)) * fdRad(st->ph); found = (dh * dh + da * da) < 0.007f; }
      if (st->hideT > hideMin + 25.0f) found = true;  // never get stuck
    }
    if (found) {
      st->state = 1; st->foundT = 0.0f;
      const int cnt = SEGMENT.check3 ? 80 : 25;
      st->n = 0;
      for (int k = 0; k < cnt; k++) {
        FdP& p = st->p[st->n++];
        const float th = hwRand() * HW_TAU, v = 0.08f + 0.3f * hwRand();
        p.h = st->ph; p.a = st->pa; p.vh = v * cos_approx(th) + 0.05f; p.va = v * sin_approx(th); p.life = 0.0f; p.max = 1.2f + 1.3f * hwRand(); p.k = k & 1;
      }
    }
  } else {
    st->foundT += dts;
    if (st->foundT > 3.0f) { st->state = 0; st->hideT = 0.0f; st->ph = 0.15f + 0.7f * hwRand(); st->pa = hwRand() * HW_TAU; }
  }
  const float flash = (st->state == 1 && SEGMENT.check3) ? expf(-st->foundT * 2.0f) : 0.0f;
  const float amb = SEGMENT.custom2 / 255.0f * 1.5f;
  for (int i = 0; i < len; i++) {
    const float h = hwHeight(i, len), az = hwPixAz(i, h, N);
    uint32_t col = hwColor(tree, 0.5f + 0.4f * fdNoiseP(az * 8.0f, h * 10.0f + tt * 0.05f, 8));
    if (SEGMENT.check2 && amb > 0.0f) {
      float g = xmTwinkle(i, tt, amb, 107); if (g > 0.0f) col = color_add(col, hwColor(hwMix(pick, tree, 0.3f), g));
      g = xmTwinkle(i, tt * 1.2f, amb * 0.6f, 109); if (g > 0.0f) col = color_add(col, hwColor(spark, g * 0.8f));
    }
    if (flash > 0.0f) {
      col = color_add(col, hwColor(pick, 0.5f * flash));
      const float g = xmTwinkle(i, tt * 3.0f, 6.0f * flash, 113); if (g > 0.0f) col = color_add(col, hwColor(spark, g));
    }
    SEGMENT.setPixelColor(i, col);
  }
  if (SEGMENT.check1 && st->state == 0) hwBlob(len, N, sh, saA, 0.09f, 0.09f, 0xFFF0C0, 0.4f);
  // the pickle: peeks in, glows brighter when found
  const float pk = st->state == 0 ? hwSmooth(st->hideT / 1.5f) * (0.55f + 0.15f * sin_approx(tt * 2.0f)) : 1.0f + 0.6f * flash;
  if (st->state == 0 || st->foundT < 1.0f) {
    const float k = st->state == 0 ? pk : pk * (1.0f - st->foundT);
    hwBlob(len, N, st->ph, st->pa, 0.045f * sz, 0.02f * sz, pick, k);
    hwBlob(len, N, st->ph + 0.015f * sz, st->pa, 0.01f, 0.01f, spark, 0.5f * k * (0.5f + 0.5f * sin_approx(tt * 5.0f)));
  }
  for (int j = 0; j < st->n; ) {
    FdP& p = st->p[j];
    p.life += dts; if (p.life >= p.max || st->state == 0) { st->p[j] = st->p[--st->n]; continue; }
    p.vh -= 0.12f * dts;
    p.h += p.vh * dts;
    p.a += p.va / max(fdRad(hwClamp01(p.h)), 0.06f) * dts;
    const float k = (1.0f - p.life / p.max) * (0.6f + 0.4f * sin_approx(p.life * 25.0f + j));
    hwBlob(len, N, p.h, p.a, 0.009f, 0.013f, p.k ? spark : pick, 1.3f * k);
    j++;
  }
}
static const char _data_FX_MODE_PICKLE_HUNT[] PROGMEM = "Fun Day Pickle Hunt@Search spd,Hide time,Pickle size,Amb sprk,Wraps,Search,Amb sprks,Party;Pickle,Tree,Sprk;;1;sx=90,ix=60,c1=120,c2=110,c3=12,o1=1,o2=1,o3=1,k0=70FF20,k1=004418,k2=FFFFFF";
// AI: end

// AI: below section was generated by an AI
/*
 * Tree Mapper
 * Camera-mapping helper. Record the tree on video while this runs; the video is
 * then processed to find where every pixel sits on the tree.
 * Sequence (repeats forever):
 *   start marker: 3 full-strand flashes, then 1 s dark
 *   pixels 0..N-1 lit one at a time (every 50th pixel red as a timing check, others Color 1)
 *   end marker: 2 full-strand flashes, then 5 s dark
 * Speed slider = time per pixel (60-570 ms). Intensity = pixel brightness (keep low).
 * Timing is fixed so the video can be decoded from the start marker alone.
 */
void mode_tree_mapper(void) {
  const uint16_t len = SEGLEN;
  if (SEGENV.call == 0) SEGENV.step = strip.now;

  const uint32_t stepMs  = 60 + (uint32_t)SEGMENT.speed * 2;
  const uint32_t flashOn = 300, flashOff = 300;
  const uint32_t startLen = 3 * (flashOn + flashOff) + 1000;
  const uint32_t pixLen   = (uint32_t)len * stepMs;
  const uint32_t endLen   = 2 * (flashOn + flashOff) + 5000;
  const uint32_t cycle    = startLen + pixLen + endLen;

  const uint8_t lvl = SEGMENT.intensity;
  const uint32_t c1 = SEGCOLOR(0) ? SEGCOLOR(0) : WHITE;
  const uint32_t pixColor = color_blend(BLACK, c1, lvl);
  const uint32_t markColor = color_blend(BLACK, RED, lvl);
  const uint32_t flashColor = color_blend(BLACK, WHITE, lvl);

  uint32_t t = (strip.now - SEGENV.step) % cycle;
  SEGMENT.fill(BLACK);

  if (t < startLen) {                                  // start marker
    if (t < 3 * (flashOn + flashOff) && (t % (flashOn + flashOff)) < flashOn) SEGMENT.fill(flashColor);
    return;
  }
  t -= startLen;
  if (t < pixLen) {                                    // one pixel at a time
    const uint16_t i = t / stepMs;
    const uint32_t inStep = t % stepMs;
    if (inStep < (stepMs * 3) / 4)                     // short dark gap between pixels
      SEGMENT.setPixelColor(i, (i % 50 == 0) ? markColor : pixColor);
    return;
  }
  t -= pixLen;                                         // end marker
  if (t < 2 * (flashOn + flashOff) && (t % (flashOn + flashOff)) < flashOn) SEGMENT.fill(flashColor);
}
static const char _data_FX_MODE_TREE_MAPPER[] PROGMEM = "Tree Mapper@Time/px,Bright;Pixel;;1;sx=45,ix=90,k0=FFFFFF";
// AI: end

// AI: below section was generated by an AI
/*
 * 3D effects for the mapped pine tree.
 * Each pixel is lit by where it really sits on the tree (tree_map3d.h, from the
 * camera mapping), not by its place on the strand.
 * x = left/right from the street, y = height 0..1, z = toward the street.
 * Pixels past the end of the map (or a segment that doesn't start at pixel 0
 * of the map) use the strand order as a rough height instead.
 */

struct T3P { float x, y, z, a; uint16_t i; };
struct T3State { uint32_t last; float tt; };

static constexpr float T3_TAU = 6.28318531f;

static inline float t3Frac(float v) { return v - floorf(v); }
static inline float t3Clamp(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }
static inline float t3Hash(uint32_t n) {             // 0..1, stable for a given n
  n ^= n >> 16; n *= 0x7feb352dU; n ^= n >> 15; n *= 0x846ca68bU; n ^= n >> 16;
  return (n & 0xFFFFFF) * (1.0f / 16777216.0f);
}
static inline float t3HashS(uint32_t seed, uint32_t k) { return t3Hash(seed * 7919U + k * 104729U + 17U); }
static inline bool t3Sparkle(const T3P& p, float T, float rate) {
  return t3Hash((uint32_t)p.i * 2654435761U ^ ((uint32_t)(T * 12.0f) * 40503U + 7U)) < rate;
}
static inline float t3ConeR(float y) { return trConeR(y); }   // real tree radius at height y
static void t3Point(uint16_t i, T3P& p) {
  const uint16_t idx = SEGMENT.start + i;
  p.i = i;
  if (idx < TREE3D_N) {
    p.x = (int8_t)pgm_read_byte(&tree3d_x[idx]) * TREE3D_XZ_SCALE;
    p.y = pgm_read_byte(&tree3d_y[idx]) * TREE3D_Y_SCALE;
    p.z = (int8_t)pgm_read_byte(&tree3d_z[idx]) * TREE3D_XZ_SCALE;
    p.a = trMapA(idx);                                // precomputed angle around the trunk
  } else {                                            // not mapped: rough spiral guess
    const uint16_t len = SEGLEN;
    p.y = len > 1 ? (float)i / (len - 1) : 0.0f;
    const float a = t3Frac(p.y * 20.0f) * T3_TAU, r = t3ConeR(p.y);
    p.x = cos_approx(a) * r; p.z = sin_approx(a) * r; p.a = a;
  }
}
// advances effect time; Speed slider = 0.2x .. 3x. Returns false if out of memory.
static bool t3Time(float& T) {
  if (!SEGENV.allocateData(sizeof(T3State))) return false;
  T3State* st = reinterpret_cast<T3State*>(SEGENV.data);
  if (SEGENV.call == 0) { st->last = strip.now; st->tt = 0.0f; }
  uint32_t d = strip.now - st->last; if (d > 60) d = 60;
  st->last = strip.now;
  st->tt += d * 0.001f * (0.2f + SEGMENT.speed / 255.0f * 2.8f);
  if (st->tt > 3600.0f) st->tt -= 3600.0f;
  T = st->tt;
  return true;
}
struct T3C { float r, g, b; };
static inline T3C t3C(uint32_t c) { return { (float)R(c), (float)G(c), (float)B(c) }; }
static inline T3C t3Pal(float u) { return t3C(SEGMENT.color_from_palette((uint16_t)(t3Frac(u) * 255.0f), false, true, 0)); }
static inline T3C t3Mul(T3C c, float k) { return { c.r * k, c.g * k, c.b * k }; }
static inline T3C t3Lerp(T3C a, T3C b, float t) { return { a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t }; }
static inline T3C t3Add(T3C a, T3C b) { return { a.r + b.r, a.g + b.g, a.b + b.b }; }
static inline void t3Set(uint16_t i, T3C c) {
  auto q = [](float v) -> uint8_t { return v <= 0.0f ? 0 : (v >= 255.0f ? 255 : (uint8_t)v); };
  SEGMENT.setPixelColor(i, RGBW32(q(c.r), q(c.g), q(c.b), 0));
}
static const T3C T3_WHITE = { 255, 255, 255 }, T3_BLACK = { 0, 0, 0 };
static inline uint32_t t3Or(uint32_t c, uint32_t fb) { return (c == BLACK || c == DEFAULT_COLOR) ? fb : c; }

// --- 3D Rising Plane: color fills up from the ground, holds, then drains ---
void mode_3d_rising_plane(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  const float cyc = fmodf(T * 0.12f, 2.0f), lvl = (cyc < 1.0f ? cyc : 2.0f - cyc) * 1.15f;
  const float rate = 0.005f + SEGMENT.intensity / 255.0f * 0.06f;
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p);
    const float d = lvl - p.y;
    const T3C col = t3Pal(floorf(T * 0.06f) * 0.25f + p.y * 0.25f);
    T3C c = T3_BLACK;
    if (d > 0.04f)       c = t3Sparkle(p, T, rate) ? T3_WHITE : col;
    else if (d > -0.03f) c = t3Sparkle(p, T, 0.45f) ? T3C{255, 255, 240} : t3Mul(col, 0.6f);
    t3Set(i, c);
  }
}
static const char _data_FX_MODE_3D_RISING_PLANE[] PROGMEM = "3D Rising Plane@!,Sprks;;!;1;ix=80";

// --- 3D Tilted Sweep: a slanted plane washes across the tree, turning each pass ---
void mode_3d_tilted_sweep(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  const float ang = T * 0.15f, tilt = 0.3f + SEGMENT.intensity / 255.0f * 1.2f;
  const float nx = cos_approx(ang) * sin_approx(tilt), nz = sin_approx(ang) * sin_approx(tilt), ny = cos_approx(tilt);
  const float pos = fmodf(T * 0.25f, 1.6f) - 0.8f, pass = floorf(T * 0.25f / 1.6f);
  const T3C ahead = t3Mul(t3Pal(pass * 0.25f), 0.25f), behind = t3Pal(0.5f + pass * 0.25f);
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p);
    const float e = p.x * nx + (p.y - 0.5f) * ny + p.z * nz - pos;
    t3Set(i, e < 0.0f ? behind : (e < 0.05f ? T3C{255, 255, 230} : ahead));
  }
}
static const char _data_FX_MODE_3D_TILTED_SWEEP[] PROGMEM = "3D Tilted Sweep@!,Tilt;;!;1;";

// --- 3D Lighthouse: Whitefish Point style - white steel lattice tower with a red-domed lantern ---
// Lower part = white skeletal tower (from the base of the tree):
// four legs (between the faces), X cross-braces and ring braces in three tiers, and the white
// center column facing the street and the back. Top = white flare, black gallery, white watch room,
// black upper gallery, glowing lantern with a circling beam, red dome and red ball on top.
// Colors: 1 = beam, 2 = tower (white), 3 = sky. Sliders: Light size (height of the glowing lantern
// and width of the beam), Top size (the whole lantern head), Lattice thickness.
// Checkbox: Blue sky (light the gaps in the lattice blue; off = only the lighthouse lights up).
// Checkbox: Twinkle - the lattice tower breathes with a slow, calm twinkle, each pixel on its own rhythm.
// Checkbox: Fitzgerald - every few minutes the beam stops and the tower dims for a memorial to the
// SS Edmund Fitzgerald (lost off Whitefish Point, Nov 10 1975): the lantern tolls like the ship's bell
// 29 times, one for each of the crew, each toll rippling down the tower in bronze, then a 30th white
// toll for all sailors lost on the Great Lakes, before the light comes back.
void mode_3d_lighthouse(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  const T3C beamC = t3C(t3Or(SEGCOLOR(0), 0xFFE6B4));   // warm white lamp
  const T3C white = t3C(t3Or(SEGCOLOR(1), 0xEBEBEB));   // white steel
  const T3C sky   = t3C(t3Or(SEGCOLOR(2), 0x0A2A80));   // daytime blue
  const T3C red = { 230, 12, 8 }, glass = { 255, 190, 70 };
  const float sandTop = 0.0f;                           // tower starts at the base of the tree
  const float headBot = 1.0f - (0.24f + SEGMENT.custom2 / 255.0f * 0.24f); // lantern head = top 24%..48%
  const float lw      = 0.006f + SEGMENT.custom3 / 31.0f * 0.02f;        // lattice half-thickness (tree heights)
  const T3C   skyC    = SEGMENT.check1 ? t3Mul(sky, 0.75f) : T3_BLACK;
  // lantern head layout: band weights, normalized so Light size grows the lantern and the rest make room
  const float ls = SEGMENT.custom1 / 255.0f, wLamp = 0.10f + 2.9f * ls * ls; // lantern up to ~80% of the head
  const float wSum  = 0.08f + 0.08f + 0.20f + 0.07f + wLamp + 0.24f + 0.08f;
  const float hFlare = 0.08f / wSum, hGal = hFlare + 0.08f / wSum, hWatch = hGal + 0.20f / wSum;
  const float hGal2 = hWatch + 0.07f / wSum, hLamp = hGal2 + wLamp / wSum, hDome = hLamp + 0.24f / wSum;
  const float core = 0.08f + ls * 0.55f;                // half-width of the hot beam center, radians
  const float beam = fmodf(T * 1.4f, T3_TAU), trail = 0.6f + SEGMENT.intensity / 255.0f * 3.0f;
  const float latH = fmaxf(headBot - sandTop, 0.05f), tierH = latH / 3.0f;
  const float LH_QTR = T3_TAU * 0.25f, LH_HALF = T3_TAU * 0.5f;
  // Fitzgerald memorial timing (effect-time units; Speed slider scales it)
  constexpr float FZ_NORMAL = 45.0f, FZ_LEAD = 3.0f, FZ_GAP = 3.5f, FZ_TAIL = 5.0f;
  constexpr float FZ_LEN = FZ_LEAD + 30.0f * FZ_GAP + FZ_TAIL;
  float fzMix = 0.0f, fzEnv = 0.0f, fzRing = -1.0f; T3C fzBell = { 255, 140, 40 }; // bronze
  if (SEGMENT.check2) {
    const float m = fmodf(T, FZ_NORMAL + FZ_LEN) - FZ_NORMAL;   // < 0 = normal lighthouse
    if (m >= 0.0f) {
      fzMix = fminf(1.0f, fminf(m / FZ_LEAD, (FZ_LEN - m) / FZ_TAIL));
      const float tm = m - FZ_LEAD;
      if (tm >= 0.0f) {
        const int k = (int)(tm / FZ_GAP);
        if (k < 30) {
          const float dt = tm - k * FZ_GAP;
          fzEnv = fmaxf(0.0f, 1.0f - dt / 2.4f); fzEnv *= fzEnv;
          fzRing = headBot - dt * 0.45f;                       // the toll travels down the tower
          if (k == 29) fzBell = { 255, 245, 225 };             // 30th toll: all sailors lost on the Lakes
        }
      }
    }
  }
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p);
    const float tex = 0.86f + 0.14f * t3Hash((uint32_t)p.i * 2654435761U + 99U);
    T3C c; bool lamp = false;
    if (p.y < headBot) {
      const float r = fmaxf(t3ConeR(p.y), 0.04f);
      const float ty = (p.y - sandTop) / latH;           // 0..1 up the lattice
      c = skyC;
      // center column, facing the street (front) and the back
      float dF = fabsf(fmodf(p.a - LH_QTR + LH_HALF + T3_TAU, T3_TAU) - LH_HALF);
      float dB = fabsf(fmodf(p.a - 3.0f * LH_QTR + LH_HALF + T3_TAU, T3_TAU) - LH_HALF);
      if (fminf(dF, dB) * r < 0.035f) c = t3Mul(white, 0.75f * tex);
      // panel between two legs: legs sit at 45/135/225/315 degrees
      const float q = fmodf(p.a - LH_QTR * 0.5f + T3_TAU, LH_QTR), u = q / LH_QTR;
      const float arcW = r * LH_QTR;
      const float tv = ty * 3.0f, v = tv - floorf(tv);
      if (fminf(fabsf(u - v), fabsf(u - (1.0f - v))) * fminf(arcW, tierH) < lw * 0.7f) c = t3Mul(white, 0.9f); // X braces
      if (fminf(v, 1.0f - v) * tierH < lw * 0.8f && ty > 0.04f) c = white;                                     // ring braces
      if (fminf(q, LH_QTR - q) * r < lw * 1.2f) c = white;                                                     // legs
      if (SEGMENT.check3 && (c.r + c.g + c.b) > 1.0f) {
        // slow, calm twinkle: each pixel softly breathes on its own 8-20 second rhythm
        const float h1 = t3Hash((uint32_t)p.i * 747796405U + 11U), h2 = t3Hash((uint32_t)p.i * 2891336453U + 5U);
        const float tw = 0.5f + 0.5f * sin_approx(T * (0.20f + 0.30f * h2) + h1 * T3_TAU);
        c = t3Mul(c, 0.55f + 0.45f * tw * tw);
      }
    } else {
      const float h = (p.y - headBot) / (1.0f - headBot); // 0..1 up the lantern head
      if      (h < hFlare) c = t3Mul(white, 0.8f);         // flared underside of the gallery
      else if (h < hGal) c = T3_BLACK;                    // black lower gallery
      else if (h < hWatch) c = t3Mul(white, 0.85f * tex);  // white watch room
      else if (h < hGal2) c = T3_BLACK;                    // black upper gallery
      else if (h < hLamp) {                               // lantern glass with the circling beam
        lamp = true;
        float diff = fmodf(beam - p.a, T3_TAU); if (diff < 0.0f) diff += T3_TAU;
        if (diff < core) c = T3_WHITE;
        else { float k = 1.0f - diff / trail; k = k > 0.0f ? k * k : 0.0f; c = t3Add(t3Mul(glass, 0.3f), t3Mul(beamC, k)); }
      }
      else if (h < hDome) c = t3Mul(red, 0.9f);           // red dome
      else                c = red;                        // red ball on top
    }
    if (fzMix > 0.0f) {
      // memorial: beam stops, tower dims, the lantern tolls and each toll ripples down the tower
      T3C m = lamp ? t3Add(t3Mul(glass, 0.08f), t3Mul(fzBell, fzEnv)) : t3Mul(c, 0.22f);
      if (!lamp && fzRing > -0.5f) {
        const float d = fabsf(p.y - fzRing);
        if (d < 0.05f && (c.r + c.g + c.b) > 1.0f) m = t3Add(m, t3Mul(fzBell, fzEnv * (1.0f - d / 0.05f)));
      }
      c = t3Lerp(c, m, fzMix);
    }
    t3Set(i, c);
  }
}
static const char _data_FX_MODE_3D_LIGHTHOUSE[] PROGMEM = "3D Lighthouse@!,Trail len,Light size,Top size,Lattice,Blue sky,Fitzgerald,Twnk;Beam,Tower,Sky;;1;ix=110,c1=80,c2=110,o3=1";

// --- 3D Starburst: rings of color burst outward from a random spot inside the tree ---
void mode_3d_starburst(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  const float P = 3.2f; const uint32_t n = (uint32_t)(T / P); const float t = t3Frac(T / P);
  const float cy = 0.25f + t3HashS(n, 0) * 0.6f, cr = t3ConeR(cy) * t3HashS(n, 1), ca = t3HashS(n, 2) * T3_TAU;
  const float cx = cos_approx(ca) * cr, cz = sin_approx(ca) * cr, R = t * 1.1f, hue = t3HashS(n, 3);
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p);
    const float dx = p.x - cx, dy = p.y - cy, dz = p.z - cz, dist = sqrtf(dx * dx + dy * dy + dz * dz);
    T3C c = T3_BLACK;
    if (fabsf(dist - R) < 0.05f) c = t3Sparkle(p, T, 0.3f) ? T3_WHITE : t3Pal(hue);
    else if (dist < R)           c = t3Mul(t3Pal(hue + dist * 0.6f), fmaxf(0.0f, 0.5f - (R - dist) * 1.4f));
    t3Set(i, c);
  }
}
static const char _data_FX_MODE_3D_STARBURST[] PROGMEM = "3D Starburst@!;;!;1;";

// --- 3D Aurora Clouds: soft color clouds drift through the volume of the tree ---
void mode_3d_aurora_clouds(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  const float s = T * 0.35f, sc = 0.5f + SEGMENT.intensity / 255.0f * 1.0f;
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p);
    const float X = p.x * 6.0f * sc, Y = p.y * 5.0f * sc, Z = p.z * 6.0f * sc;
    const float v = sin_t(X + s) + sin_t(Y * 1.3f - s * 0.7f) + sin_t(Z * 1.1f + s * 0.9f) + sin_t((X + Y + Z) * 0.7f + s * 0.5f);
    const float u = (v + 4.0f) * 0.125f;
    const float b = 0.25f + 0.75f * fmaxf(0.0f, sin_t(u * T3_TAU * 1.5f + s));
    t3Set(i, t3Mul(t3Pal(u * 1.5f + s * 0.05f), b));
  }
}
static const char _data_FX_MODE_3D_AURORA_CLOUDS[] PROGMEM = "3D Aurora Clouds@!,Cloud size;;!;1;";

// --- FRZ: Frozen-style winter magic effects ---
// These work in a normalized tree space: x and z are divided by the tree's base radius so the tree
// spans about -1..1 side to side (z = -1 is the street side), and y stays 0 (base) .. 1 (top).
// Each cycle picks a new random pixel on the tree as its starting point.
static constexpr float FRZ_INV_R = 1.0f / 0.2568f;
static const T3C FRZ_NIGHT = { 2, 6, 20 };
struct FrzV { float x, y, z; };
static inline FrzV frzN(const T3P& p) { return { p.x * FRZ_INV_R, p.y, -p.z * FRZ_INV_R }; }
static inline float frzDist(const FrzV& a, const FrzV& b) {
  const float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z; return sqrtf(dx * dx + dy * dy + dz * dz);
}
// a random pixel on the real tree, the same one for a given cycle number and key
static FrzV frzSeed(uint32_t cyc, uint32_t k) {
  uint16_t idx = (uint16_t)(t3HashS(cyc, k) * TREE3D_N); if (idx >= TREE3D_N) idx = TREE3D_N - 1;
  const float x = (int8_t)pgm_read_byte(&tree3d_x[idx]) * TREE3D_XZ_SCALE;
  const float y = pgm_read_byte(&tree3d_y[idx]) * TREE3D_Y_SCALE;
  const float z = (int8_t)pgm_read_byte(&tree3d_z[idx]) * TREE3D_XZ_SCALE;
  return { x * FRZ_INV_R, y, -z * FRZ_INV_R };
}
static inline float frzH(int a, int b, int c) { return t3Hash((uint32_t)a * 73856093U ^ (uint32_t)b * 19349663U ^ (uint32_t)c * 83492791U); }
static inline float frzL(float a, float b, float t) { return a + (b - a) * t; }
// smooth 3D value noise, 0..1
static float frzNoise(float x, float y, float z) {
  const float fx = floorf(x), fy = floorf(y), fz = floorf(z);
  const int xi = (int)fx, yi = (int)fy, zi = (int)fz;
  float u = x - fx, v = y - fy, w = z - fz;
  u = u * u * (3.0f - 2.0f * u); v = v * v * (3.0f - 2.0f * v); w = w * w * (3.0f - 2.0f * w);
  return frzL(frzL(frzL(frzH(xi, yi, zi), frzH(xi + 1, yi, zi), u), frzL(frzH(xi, yi + 1, zi), frzH(xi + 1, yi + 1, zi), u), v),
              frzL(frzL(frzH(xi, yi, zi + 1), frzH(xi + 1, yi, zi + 1), u), frzL(frzH(xi, yi + 1, zi + 1), frzH(xi + 1, yi + 1, zi + 1), u), v), w);
}
// soft twinkle: each pixel peaks briefly at its own pace; 0..1
static inline float frzTw(const T3P& p, float T, float rate) {
  const float r1 = t3Hash(p.i * 2971U + 3U), r2 = t3Hash(p.i * 6151U + 9U);
  float s = sin_t(T * rate * (0.6f + r1 * 0.9f) + r2 * 80.0f);
  if (s <= 0.0f) return 0.0f;
  const float s2 = s * s, s4 = s2 * s2, s8 = s4 * s4; return s8 * s8 * s8;   // sin^24
}
static inline float frzAngDiff(float a, float b) {
  float d = fmodf(a - b, T3_TAU); if (d > 3.14159265f) d -= T3_TAU; if (d < -3.14159265f) d += T3_TAU; return d;
}
static inline float frzSmooth(float a, float b, float v) { const float t = t3Clamp((v - a) / (b - a)); return t * t * (3.0f - 2.0f * t); }
// Ice, Lavender, Deep blue color slots
static inline void frzColors(T3C& ice, T3C& lav, T3C& deep) {
  ice = t3C(t3Or(SEGCOLOR(0), 0x78C8FF)); lav = t3C(t3Or(SEGCOLOR(1), 0xB9A0FF)); deep = t3C(t3Or(SEGCOLOR(2), 0x061030));
}
// frosted ice with glitter
static inline T3C frzIcy(const T3P& p, const FrzV& v, float T, float k, T3C ice, T3C deep) {
  const T3C base = t3Lerp(deep, ice, k + 0.25f * frzNoise(v.x * 5.0f + T * 0.2f, v.y * 5.0f, v.z * 5.0f));
  return t3Lerp(base, T3_WHITE, frzTw(p, T, 2.5f));
}

// --- FRZ Frost Bloom: frost grows outward from a random spot on the tree on a ragged front, glitters, then melts away ---
void mode_frz_frost_bloom(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  T3C ice, lav, deep; frzColors(ice, lav, deep);
  const uint32_t cyc = (uint32_t)(T / 10.0f); const float ph = t3Frac(T / 10.0f);
  const FrzV s = frzSeed(cyc, 1);
  const float rag = 0.1f + SEGMENT.intensity / 255.0f * 0.5f;                // Intensity: how ragged the front is
  const float R = ph < 0.7f ? ph / 0.7f * 2.4f : 2.4f;
  const float fade = ph > 0.85f ? 1.0f - (ph - 0.85f) / 0.15f : 1.0f;
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p); const FrzV v = frzN(p);
    const float dE = frzDist(v, s) + (frzNoise(v.x * 4.0f, v.y * 4.0f, v.z * 4.0f) - 0.5f) * rag * 2.0f;
    if (dE < R) {
      T3C c = frzIcy(p, v, T, 0.55f, ice, deep);
      if (ph < 0.7f && R - dE < 0.12f) c = t3Lerp(c, T3_WHITE, 1.0f - (R - dE) / 0.12f);   // white-hot leading edge
      t3Set(i, t3Mul(c, fade));
    } else {
      t3Set(i, t3Add(FRZ_NIGHT, t3Mul(T3_WHITE, frzTw(p, T, 1.0f) * 0.15f)));
    }
  }
}
static const char _data_FX_MODE_FRZ_FROST_BLOOM[] PROGMEM = "FRZ Frost Bloom@!,Ragged;Ice,Lavender,Deep blue;;1;k0=78C8FF,k1=B9A0FF,k2=061030";

// --- FRZ Ice Palace: faceted ice walls snap into place outward from a random spot, shimmer, then dissolve ---
void mode_frz_ice_palace(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  T3C ice, lav, deep; frzColors(ice, lav, deep);
  const uint32_t cyc = (uint32_t)(T / 11.0f); const float ph = t3Frac(T / 11.0f);
  const FrzV s = frzSeed(cyc, 2);
  const float sectors = 4.0f + floorf(SEGMENT.intensity / 255.0f * 8.0f);   // Intensity: number of facets
  const float R = ph < 0.6f ? ph / 0.6f * 2.7f : 2.7f;
  const float fade = ph > 0.88f ? 1.0f - (ph - 0.88f) / 0.12f : 1.0f;
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p); const FrzV v = frzN(p);
    const float a = p.a / T3_TAU;                                             // 0..1 around the trunk
    const uint32_t sec = (uint32_t)(a * sectors), band = (uint32_t)(v.y * 7.0f);
    const float fh = t3HashS(sec * 16U + band + cyc * 131U, 7);
    const float dRev = frzDist(v, s) + 0.35f * fh;                            // each facet appears whole, a little after its neighbors
    if (dRev < R) {
      T3C c = t3Lerp(ice, lav, fh);
      c = t3Mul(c, 0.3f + 0.5f * (0.5f + 0.5f * sin_t(v.y * 10.0f - T * 3.0f + sec)));
      if (t3Frac(a * sectors) < 0.07f || t3Frac(v.y * 7.0f) < 0.09f) c = t3Lerp(c, T3_WHITE, 0.55f);   // bright seams
      if (ph < 0.6f && R - dRev < 0.06f) c = T3_WHITE;
      if (ph >= 0.6f) c = t3Lerp(c, T3_WHITE, frzTw(p, T, 3.0f));
      t3Set(i, t3Mul(c, fade));
    } else {
      t3Set(i, t3Add(FRZ_NIGHT, t3Mul(T3_WHITE, frzTw(p, T, 1.5f) * 0.4f)));
    }
  }
}
static const char _data_FX_MODE_FRZ_ICE_PALACE[] PROGMEM = "FRZ Ice Palace@!,Facets;Ice,Lavender,Deep blue;;1;k0=78C8FF,k1=B9A0FF,k2=061030";

// --- FRZ Northern Lights: aurora curtains ripple across the tree; every 12 s a new aurora, drifting a new way, spreads from a random spot ---
static T3C frzAurora(const FrzV& v, float T, uint32_t cyc, T3C green, T3C teal, T3C violet, float bright) {
  const float th = t3HashS(cyc, 3) * T3_TAU, ct = cos_approx(th), st = sin_approx(th);
  const float u = v.x * ct + v.z * st, w = -v.x * st + v.z * ct;
  const float off = (float)(cyc % 97U) * 7.3f;
  const float n1 = frzNoise(u * 1.8f + T * 0.25f, T * 0.12f + off, w * 1.8f);
  const float n2 = frzNoise(u * 3.0f - T * 0.3f, 5.0f + off, w * 3.0f + T * 0.2f);
  const float cur = frzSmooth(0.42f, 0.78f, n1 * 0.7f + n2 * 0.3f);
  T3C col = t3Lerp(green, teal, frzSmooth(0.0f, 0.6f, v.y));
  col = t3Lerp(col, violet, frzSmooth(0.5f, 1.0f, v.y + 0.25f * (n2 - 0.5f)));
  const float rip = 0.65f + 0.35f * sin_t(v.y * 20.0f - T * 4.0f + n1 * 10.0f);
  return t3Mul(col, cur * rip * bright);
}
void mode_frz_northern_lights(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  const T3C green = t3C(t3Or(SEGCOLOR(0), 0x28FF8C)), teal = t3C(t3Or(SEGCOLOR(1), 0x28D2D7)), violet = t3C(t3Or(SEGCOLOR(2), 0xAA50FF));
  const uint32_t cyc = (uint32_t)(T / 12.0f) + 1U; const float ph = t3Frac(T / 12.0f);
  const FrzV s = frzSeed(cyc, 4);
  const float R = ph < 0.3f ? ph / 0.3f * 2.7f : 9.0f;                       // the new aurora takes over in the first 3.6 s
  const float bright = 0.5f + SEGMENT.intensity / 255.0f * 0.7f;             // Intensity: curtain brightness
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p); const FrzV v = frzN(p);
    const float d = frzDist(v, s);
    T3C c = frzAurora(v, T, d < R ? cyc : cyc - 1U, green, teal, violet, bright);
    if (ph < 0.3f && fabsf(R - d) < 0.08f) c = t3Lerp(c, t3Lerp(teal, T3_WHITE, 0.5f), 0.5f);   // soft glowing seam where the new one spreads
    const float lit = (c.r + c.g + c.b) / 765.0f;
    c = t3Add(t3Add(FRZ_NIGHT, c), t3Mul(T3_WHITE, frzTw(p, T, 1.2f) * 0.5f * (1.0f - t3Clamp(lit * 2.0f))));
    t3Set(i, c);
  }
}
static const char _data_FX_MODE_FRZ_NORTHERN_LIGHTS[] PROGMEM = "FRZ Northern Lights@!,Bright;Green,Teal,Violet;;1;k0=28FF8C,k1=28D2D7,k2=AA50FF";

// --- FRZ Snowflake Burst: ice shells burst out from random spots on the tree, leaving frost glitter behind ---
void mode_frz_snowflake_burst(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  T3C ice, lav, deep; frzColors(ice, lav, deep);
  const float P = 2.2f; const uint32_t cur = (uint32_t)(T / P);
  const float linger = 1.3f - SEGMENT.intensity / 255.0f * 1.0f;              // Intensity: how long the frost lingers
  FrzV c0[3]; float age[3]; bool on[3];
  for (int j = 0; j < 3; j++) {
    on[j] = cur >= (uint32_t)j;
    const uint32_t id = cur - j; age[j] = T - id * P; c0[j] = frzSeed(id, 5);
  }
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p); const FrzV v = frzN(p);
    T3C c = FRZ_NIGHT;
    for (int j = 0; j < 3; j++) {
      if (!on[j]) continue;
      const float d = frzDist(v, c0[j]), R = age[j] * 0.9f, q = (d - R) / 0.07f;
      const float shell = expf(-q * q) * expf(-age[j] * 0.35f);
      const T3C sc = t3Mul(t3Lerp(ice, T3_WHITE, shell), shell);
      c = { fmaxf(c.r, sc.r), fmaxf(c.g, sc.g), fmaxf(c.b, sc.b) };
      if (d < R) {
        const T3C fr = t3Add(t3Mul(ice, 0.28f * expf(-age[j] * 0.6f * linger)), t3Mul(T3_WHITE, frzTw(p, T, 3.0f) * 0.9f * expf(-age[j] * 0.45f * linger)));
        c = { fmaxf(c.r, fr.r), fmaxf(c.g, fr.g), fmaxf(c.b, fr.b) };
      }
    }
    t3Set(i, c);
  }
}
static const char _data_FX_MODE_FRZ_SNOWFLAKE_BURST[] PROGMEM = "FRZ Snowflake Burst@!,Frost linger;Ice,Lavender,Deep blue;;1;k0=78C8FF,k1=B9A0FF,k2=061030";

// --- FRZ Ice Staircase: steps of ice form one at a time, spiraling up the tree; at the top the tree bursts into pink, purple and blue sparkles ---
void mode_frz_ice_staircase(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  const T3C ice = t3C(t3Or(SEGCOLOR(0), 0x78C8FF)), pink = t3C(t3Or(SEGCOLOR(1), 0xFF50B4)), purple = t3C(t3Or(SEGCOLOR(2), 0xA050FF));
  const T3C blue = { 50, 110, 255 }, deep = { 6, 16, 48 };
  const int S = 20; const float step = 0.45f, build = S * step, show = 4.0f, C = build + show;
  const float ph = fmodf(T, C); const int lit = (int)(ph / step);
  const float width = 0.5f + SEGMENT.intensity / 255.0f * 0.8f;              // Intensity: step width
  const float fade = ph > C - 0.8f ? (C - ph) / 0.8f : 1.0f;
  const T3C base = t3Add(FRZ_NIGHT, t3Mul(ice, 0.08f)), stepCol = t3Lerp(deep, ice, 0.75f);
  const FrzV mid = { 0.0f, 0.4f, 0.0f };
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p); const FrzV v = frzN(p);
    int s = (int)(v.y * S); if (s > S - 1) s = S - 1; if (s < 0) s = 0;
    const bool onStep = fabsf(frzAngDiff(p.a, s * T3_TAU / 7.0f)) < width;
    if (ph >= build) {                                                         // finale
      const float fp = ph - build;
      T3C c = t3Mul(onStep ? stepCol : base, 0.5f);
      const float R = fp * 1.8f, q = (frzDist(v, mid) - R) / 0.09f, shell = expf(-q * q);
      if (frzDist(v, mid) < R) {
        c = t3Add(c, t3Mul(t3Lerp(purple, blue, 0.5f + 0.5f * sin_t(v.y * 6.0f + T)), 0.18f));   // soft purple-blue wash
        const float rate = 0.12f + 0.4f * expf(-fp * 0.9f);                   // a dense burst that thins out
        if (t3Sparkle(p, T, rate)) {
          const uint32_t pick = (uint32_t)(t3Hash(p.i * 40503U ^ (uint32_t)(T * 12.0f) * 2654435761U) * 3.0f);
          c = pick == 0 ? pink : (pick == 1 ? purple : blue);
          if (frzTw(p, T, 6.0f) > 0.5f) c = t3Lerp(c, T3_WHITE, 0.5f);
        }
      }
      c = t3Lerp(c, t3Lerp(pink, T3_WHITE, 0.4f), shell);                    // bright pink ring as the burst spreads
      t3Set(i, t3Mul(c, fade));
    } else if (onStep && s < lit) {
      const float a = ph - s * step;
      t3Set(i, t3Lerp(stepCol, T3_WHITE, t3Clamp(expf(-a * 3.0f) * 0.9f + frzTw(p, T, 3.0f) * 0.3f)));   // flashes white as it locks in
    } else if (onStep && s == lit) {
      t3Set(i, t3Lerp(base, ice, 0.35f * (0.5f + 0.5f * sin_t(T * 12.0f))));
    } else {
      t3Set(i, base);
    }
  }
}
static const char _data_FX_MODE_FRZ_ICE_STAIRCASE[] PROGMEM = "FRZ Ice Staircase@!,Step wd;Ice,Pink,Purple;;1;k0=78C8FF,k1=FF50B4,k2=A050FF";

// --- 3D Christmas, second set: classic-lights looks and 3D shapes (uses the FRZ normalized tree space) ---
static const T3C XM_RED = { 255, 18, 12 }, XM_GREEN = { 10, 190, 40 }, XM_GOLD = { 255, 170, 30 }, XM_WARM = { 255, 154, 60 };
static const T3C XM_PINE = { 3, 40, 14 }, XM_BLUE = { 40, 70, 255 }, XM_SILVER = { 200, 215, 255 }, XM_MAG = { 255, 40, 140 };
static const T3C XM_DEEP = { 6, 16, 48 };
static constexpr float XM_YS = FRZ_INV_R;            // multiply heights by this for true tree proportions (round shapes)

// position of map pixel idx in the normalized tree space
static FrzV xmPix(uint16_t idx) {
  if (idx >= TREE3D_N) idx = TREE3D_N - 1;
  const float x = (int8_t)pgm_read_byte(&tree3d_x[idx]) * TREE3D_XZ_SCALE;
  const float y = pgm_read_byte(&tree3d_y[idx]) * TREE3D_Y_SCALE;
  const float z = (int8_t)pgm_read_byte(&tree3d_z[idx]) * TREE3D_XZ_SCALE;
  return { x * FRZ_INV_R, y, -z * FRZ_INV_R };
}
static inline uint16_t xmRandIdx(uint32_t a, uint32_t k) { uint16_t i = (uint16_t)(t3HashS(a, k) * TREE3D_N); return i >= TREE3D_N ? TREE3D_N - 1 : i; }
static inline float xmConeR(float y) { return t3ConeR(t3Clamp(y)) * FRZ_INV_R; }   // outer radius at height y, normalized
static inline T3C xmPick5(float h, T3C a, T3C b, T3C c, T3C d, T3C e) {
  const int k = (int)(h * 5.0f); return k <= 0 ? a : k == 1 ? b : k == 2 ? c : k == 3 ? d : e;
}

// --- 3D Christmas Vintage Bulbs: big-bulb multicolor lights; pixels are grouped by where they sit into ~70 glowing "bulbs" ---
#define XM_BULBS 70
struct XmBulbs { T3State st; uint8_t built; uint8_t cell[TREE3D_N]; };
void mode_3d_christmas_vintage_bulbs(void) {
  if (!SEGENV.allocateData(sizeof(XmBulbs))) { mode_static(); return; }
  float T; if (!t3Time(T)) { mode_static(); return; }
  XmBulbs* d = reinterpret_cast<XmBulbs*>(SEGENV.data);
  if (SEGENV.call == 0) d->built = 0;
  FrzV seeds[XM_BULBS];
  for (int k = 0; k < XM_BULBS; k++) seeds[k] = xmPix(xmRandIdx(k, 9));
  if (!d->built) {                                                         // work out once which bulb each pixel belongs to
    for (int i = 0; i < TREE3D_N; i++) {
      const FrzV v = xmPix(i); float bd = 1e9f; uint8_t best = 0;
      for (int k = 0; k < XM_BULBS; k++) {
        const float dx = v.x - seeds[k].x, dy = v.y - seeds[k].y, dz = v.z - seeds[k].z, dd = dx * dx + dy * dy + dz * dz;
        if (dd < bd) { bd = dd; best = k; }
      }
      d->cell[i] = best;
    }
    d->built = 1;
  }
  // red, green, blue, amber, pink twice each per 11 bulbs and teal once, so teal is an accent
  static const T3C cols[11] = { XM_RED, XM_GREEN, XM_BLUE, {255,140,10}, {255,70,150}, XM_RED, XM_GREEN, XM_BLUE, {255,140,10}, {255,70,150}, {0,200,170} };
  const float warmth = SEGMENT.intensity / 255.0f * 0.36f;                  // Intensity: incandescent warmth (default about 0.18)
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p); const FrzV v = frzN(p);
    const uint16_t idx = SEGMENT.start + i;
    const int k = idx < TREE3D_N ? d->cell[idx] : (i % XM_BULBS);
    const T3C col = t3Lerp(cols[k % 11], XM_WARM, warmth);
    const float fl = 0.82f + 0.18f * frzNoise(T * 1.5f + k * 3.1f, (float)k, 0.5f);
    const float dimPh = t3Frac(T * 0.03f + t3Hash(k * 4U + 4U));
    const float dim = dimPh < 0.06f ? 0.35f + 0.65f * fabsf(dimPh / 0.03f - 1.0f) : 1.0f;   // now and then a bulb dims and warms back up
    const float glow = 0.75f + 0.25f * (1.0f - t3Clamp(frzDist(v, seeds[k]) / 0.35f));
    t3Set(i, t3Mul(col, fl * dim * glow));
  }
}
static const char _data_FX_MODE_3D_CHRISTMAS_VINTAGE_BULBS[] PROGMEM = "3D Christmas Vintage Bulbs@!,Warmth;;;1;";

// --- 3D Christmas Candle Breeze: warm incandescent glow with slow 3D drafts, and a candle flaring up now and then ---
void mode_3d_christmas_candle_breeze(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  const T3C glow = t3C(t3Or(SEGCOLOR(0), 0xFF9A3C)), deepC = { 255, 110, 20 }, bright = { 255, 200, 140 }, flareC = { 255, 215, 160 };
  const float depth = 0.3f + SEGMENT.intensity / 255.0f * 0.6f;            // Intensity: depth of the drafts (default 0.6)
  const float P = 2.6f; const uint32_t cur = (uint32_t)(T / P);
  float fAge[2]; FrzV fC[2]; bool fOn[2];
  for (int j = 0; j < 2; j++) {
    fOn[j] = cur >= (uint32_t)j; const uint32_t id = cur - j;
    fAge[j] = T - (id * P + t3HashS(id, 8) * 1.2f); fC[j] = xmPix(xmRandIdx(id, 6));
  }
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p); const FrzV v = frzN(p);
    const float b = (1.0f - depth) + depth * frzNoise(v.x * 1.5f + T * 0.5f, v.y * 2.2f - T * 0.18f, v.z * 1.5f + T * 0.2f);
    const float r1 = t3Hash(p.i * 2971U + 3U), r2 = t3Hash(p.i * 6151U + 9U);
    const float fl = 0.92f + 0.08f * sin_t(T * 9.0f * (0.7f + r1) + r2 * 50.0f);
    T3C c = t3Mul(t3Lerp(deepC, t3Lerp(glow, bright, frzSmooth(0.75f, 1.0f, b)), b), (0.35f + 0.65f * b) * fl);
    for (int j = 0; j < 2; j++) {
      if (!fOn[j] || fAge[j] < 0.0f || fAge[j] > 1.6f) continue;
      const float k = fAge[j] < 0.25f ? fAge[j] / 0.25f : expf(-(fAge[j] - 0.25f) * 2.4f);   // quick rise, slow fade
      const float fall = fmaxf(0.0f, 1.0f - frzDist(v, fC[j]) / 0.45f);
      c = t3Lerp(c, flareC, k * fall * fall * (0.85f + 0.15f * sin_t(T * 25.0f + r2 * 9.0f)));
    }
    t3Set(i, c);
  }
}
static const char _data_FX_MODE_3D_CHRISTMAS_CANDLE_BREEZE[] PROGMEM = "3D Christmas Candle Breeze@!,Draft depth;Glow;;1;k0=FF9A3C";

// --- 3D Christmas Ornament Bloom: round glass ornaments appear one by one until the tree is full, then sparkle away ---
#define XM_ORN_MAX 60
struct XmOrn { float x, y, z; uint8_t col; };
struct XmOrnState { T3State st; uint32_t cyc; float t0; uint8_t n, ready; XmOrn o[XM_ORN_MAX]; };
static void xmOrnBuild(XmOrnState* s, float R) {                           // random spots, none overlapping, until no room is left
  s->n = 0;
  for (int k = 0; k < 400 && s->n < XM_ORN_MAX; k++) {
    const FrzV c = xmPix(xmRandIdx(s->cyc * 1000U + k, 3));
    bool ok = true;
    for (int j = 0; j < s->n && ok; j++) {
      const float dx = c.x - s->o[j].x, dy = (c.y - s->o[j].y) * XM_YS, dz = c.z - s->o[j].z;
      if (dx * dx + dy * dy + dz * dz < (R * 1.6f) * (R * 1.6f)) ok = false;
    }
    if (ok) { s->o[s->n] = { c.x, c.y, c.z, (uint8_t)(t3HashS(s->cyc * 31U + k, 5) * 255.0f) }; s->n++; }
  }
}
void mode_3d_christmas_ornament_bloom(void) {
  if (!SEGENV.allocateData(sizeof(XmOrnState))) { mode_static(); return; }
  float T; if (!t3Time(T)) { mode_static(); return; }
  XmOrnState* s = reinterpret_cast<XmOrnState*>(SEGENV.data);
  if (SEGENV.call == 0) s->ready = 0;
  const float R = 0.18f + SEGMENT.intensity / 255.0f * 0.18f;               // Intensity: ornament size (default 0.27)
  const float STEP = 0.3f;
  if (!s->ready || T < s->t0) { s->cyc = 0; s->t0 = T; xmOrnBuild(s, R); s->ready = 1; }
  float len = s->n * STEP + 1.0f + 2.8f + 0.6f;
  if (T - s->t0 >= len) { s->t0 += len; s->cyc++; xmOrnBuild(s, R); len = s->n * STEP + 4.4f; if (T - s->t0 >= len) s->t0 = T; }
  const float ph = T - s->t0, full = s->n * STEP, popAt = full + 1.0f;
  const bool usePal = SEGMENT.palette != 0;                                  // Default palette: red, gold, green, silver, magenta
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p); const FrzV v = frzN(p);
    T3C c = t3Add(t3Mul(XM_PINE, 0.9f), t3Mul(XM_WARM, frzTw(p, T, 1.5f) * 0.35f));
    for (int k = 0; k < s->n; k++) {
      const float age = ph - k * STEP; if (age < 0.0f) break;
      const XmOrn& o = s->o[k];
      const float dx = v.x - o.x, dy = (v.y - o.y) * XM_YS, dz = v.z - o.z;
      const float dd = dx * dx + dy * dy + dz * dz; if (dd > R * R) continue;
      const float d = sqrtf(dd);
      const T3C col = usePal ? t3Pal(o.col / 255.0f) : xmPick5(o.col / 256.0f, XM_RED, XM_GOLD, XM_GREEN, XM_SILVER, XM_MAG);
      if (ph < popAt) {
        const float r = R * sin_t(fminf(1.0f, age / 0.35f) * 1.5707963f);    // swells into place
        if (d < r) {
          const float inv = d > 0.0f ? 1.0f / d : 0.0f;
          float hl = fmaxf(0.0f, (-0.45f * dx + 0.55f * dy - 0.7f * dz) * inv);   // highlight on the side facing the street
          hl = hl * hl * hl; hl *= hl;
          const float shade = 0.35f + 0.65f * sqrtf(fmaxf(0.0f, 1.0f - (d / r) * (d / r)));
          c = t3Lerp(t3Mul(col, shade), T3_WHITE, hl * 0.9f);
        }
      } else {                                                                // sparkle away: each pixel twinkles and winks out on its own
        const float g = ph - popAt, end = 0.4f + t3Hash(p.i * 977U + k * 131U + 17U) * 2.6f;
        if (g < end) {
          const float shade = 0.35f + 0.65f * sqrtf(fmaxf(0.0f, 1.0f - (d / R) * (d / R)));
          c = t3Sparkle(p, T * 0.833f, 0.35f) ? t3Lerp(col, T3_WHITE, 0.45f) : t3Mul(col, shade * (1.0f - 0.6f * g / end));
        }
      }
    }
    t3Set(i, c);
  }
}
static const char _data_FX_MODE_3D_CHRISTMAS_ORNAMENT_BLOOM[] PROGMEM = "3D Christmas Ornament Bloom@!,Orn size;;!;1;pal=0";

// --- 3D Christmas Crystal Kaleidoscope: a bold six-sided snowflake pattern wrapped around the trunk, slowly turning ---
void mode_3d_christmas_crystal_kaleidoscope(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  const T3C green = t3C(t3Or(SEGCOLOR(0), 0x0ABE28)), red = t3C(t3Or(SEGCOLOR(1), 0xFF120C)), gold = t3C(t3Or(SEGCOLOR(2), 0xFFAA1E));
  const float sc = 0.6f + SEGMENT.intensity / 255.0f * 0.8f;               // Intensity: pattern detail (default 1.0)
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p); const FrzV v = frzN(p);
    const float a = atan2f(v.z, v.x) + T * 0.2f, f = fabsf(t3Frac(a * 6.0f / T3_TAU / 2.0f) * 2.0f - 1.0f);   // 0..1 across each mirrored sixth
    const float r = sqrtf(v.x * v.x + v.z * v.z) / fmaxf(0.05f, xmConeR(v.y));
    const float w = 0.5f + 0.46f * sin_t((f * 2.2f + r * 1.2f + v.y * 2.2f) * sc - T * 0.8f);
    T3C c = w < 0.43f ? green : (w < 0.92f ? red : gold);                  // gold only on the crests, as an accent
    if (fabsf(w - 0.43f) < 0.05f || fabsf(w - 0.92f) < 0.012f) c = T3_WHITE; // white outlines
    t3Set(i, c);
  }
}
static const char _data_FX_MODE_3D_CHRISTMAS_KALEIDOSCOPE[] PROGMEM = "3D Christmas Crystal Kaleidoscope@!,Detail;Green,Red,Gold;;1;k0=0ABE28,k1=FF120C,k2=FFAA1E";

// --- 3D Christmas Shooting Stars: stars streak through the tree on straight 3D lines with gold or silver tails ---
void mode_3d_christmas_shooting_stars(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  const float P = 2.0f - SEGMENT.intensity / 255.0f * 1.4f;                // Intensity: how many stars (default one every 1.3 s)
  const uint32_t cur = (uint32_t)(T / P);
  struct Star { float age, o[3], d[3]; bool gold; bool on; } S[10];
  for (int j = 0; j < 10; j++) {
    const uint32_t id = cur - j; S[j].on = cur >= (uint32_t)j; if (!S[j].on) continue;
    const float a = t3HashS(id, 1) * T3_TAU, el = (t3HashS(id, 2) - 0.5f);
    S[j].d[0] = cos_approx(a) * cos_approx(el); S[j].d[1] = sin_approx(el); S[j].d[2] = sin_approx(a) * cos_approx(el);
    S[j].o[0] = (t3HashS(id, 4) - 0.5f) * 1.2f; S[j].o[1] = (0.25f + 0.6f * t3HashS(id, 5)) * 2.0f; S[j].o[2] = (t3HashS(id, 6) - 0.5f) * 1.2f;
    S[j].age = T - id * P; S[j].gold = t3HashS(id, 7) < 0.5f;
  }
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p); const FrzV v = frzN(p);
    T3C c = t3Add(t3Mul(XM_DEEP, 0.7f), t3Mul(XM_WARM, frzTw(p, T, 1.0f) * 0.3f));
    for (int j = 0; j < 10; j++) {
      if (!S[j].on) continue;
      const float along = S[j].age - 2.4f;                                  // working space: height doubled
      const float rx = v.x - S[j].o[0], ry = v.y * 2.0f - S[j].o[1], rz = v.z - S[j].o[2];
      const float proj = rx * S[j].d[0] + ry * S[j].d[1] + rz * S[j].d[2];
      const float ex = rx - proj * S[j].d[0], ey = ry - proj * S[j].d[1], ez = rz - proj * S[j].d[2];
      const float off = sqrtf(ex * ex + ey * ey + ez * ez);
      if (off > 0.16f) continue;
      const float behind = along - proj;
      if (behind < -0.06f || behind > 1.1f) continue;
      const float I = (1.0f - off / 0.16f) * (behind < 0.08f ? 1.0f : expf(-(behind - 0.08f) * 3.0f));
      c = t3Add(c, t3Mul(behind < 0.08f ? T3_WHITE : (S[j].gold ? XM_GOLD : XM_SILVER), I));
    }
    t3Set(i, c);
  }
}
static const char _data_FX_MODE_3D_CHRISTMAS_SHOOTING_STARS[] PROGMEM = "3D Christmas Shooting Stars@!,Stars;;;1;";

// --- 3D Christmas Present Pile: the tree fills with 3D gift boxes from the bottom up, then they open one by one ---
void mode_3d_christmas_present_pile(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  const float C = 16.0f; const uint32_t cyc = (uint32_t)(T / C); const float ph = fmodf(T, C);
  const float rib = 0.5f + SEGMENT.intensity / 255.0f;                      // Intensity: ribbon brightness
  const T3C ribbon = t3Mul(t3Lerp(XM_GOLD, T3_WHITE, 0.15f), fminf(1.0f, rib));
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p); const FrzV v = frzN(p);
    const float gx = (v.x + 1.2f) / 0.42f, gy = v.y / 0.14f, gz = (v.z + 1.2f) / 0.42f;
    const int cx = (int)floorf(gx), cy = (int)floorf(gy), cz = (int)floorf(gz);
    const float h = t3Hash((uint32_t)(cx * 31 + cz * 7) * 2654435761U ^ (uint32_t)cy * 40503U ^ cyc * 97U);
    const T3C col = xmPick5(h, XM_RED, XM_GREEN, XM_BLUE, XM_MAG, XM_SILVER);
    const float appear = cy * 0.95f + h * 0.8f;
    const float open = 10.0f + t3Hash((uint32_t)(cx * 977 + cz * 13 + cy) ^ (cyc + 5U) * 7919U) * 4.5f;
    if (ph < appear) { t3Set(i, t3Mul(XM_PINE, 0.5f)); continue; }
    if (ph > open) {                                                           // opened: a burst of sparkle, then empty
      const float g = ph - open;
      t3Set(i, g < 0.8f ? (t3Sparkle(p, T * 1.17f, 0.5f) ? t3Lerp(col, T3_WHITE, 0.4f) : t3Mul(col, 0.2f)) : t3Mul(XM_PINE, 0.5f));
      continue;
    }
    const float lx = t3Frac(gx), ly = t3Frac(gy), lz = t3Frac(gz);
    T3C c = t3Mul(col, 0.75f);
    if (fabsf(lx - 0.5f) < 0.12f || fabsf(lz - 0.5f) < 0.12f) c = ribbon;    // ribbon cross
    if (ly < 0.12f) c = t3Mul(c, 0.5f);                                       // shadow line between stacked boxes
    t3Set(i, t3Lerp(c, T3_WHITE, expf(-(ph - appear) * 4.0f)));              // white flash as it lands
  }
}
static const char _data_FX_MODE_3D_CHRISTMAS_PRESENT_PILE[] PROGMEM = "3D Christmas Present Pile@!,Ribbon bright;;;1;";

// --- 3D Christmas Snow Fill: a solid glow (or the palette); snow falls and piles up from the base until the tree is white, then flutters away ---
void mode_3d_christmas_snow_fill(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  const T3C glowC = t3C(t3Or(SEGCOLOR(0), 0xFF9A3C)), snowW = t3C(t3Or(SEGCOLOR(1), 0xFFFFFF));
  const bool usePal = SEGMENT.palette != 0;                                  // Default palette: the solid Glow color
  const float C = 26.0f, fill = 18.0f; const uint32_t cyc = (uint32_t)(T / C); const float ph = fmodf(T, C);
  const float L = ph < fill ? (ph / fill) * 1.08f - 0.04f : 1.1f;
  const int nF = 10 + (SEGMENT.intensity * 40) / 255;                         // Intensity: number of flakes (default 30)
  FrzV F[50];
  if (ph < fill) {
    for (int k = 0; k < nF; k++) {
      const float sp = 0.35f + 0.3f * t3HashS(k, 1), w = T * sp + t3HashS(k, 2), u = t3Frac(w);
      const uint32_t drop = (uint32_t)w;                                      // each fall picks a new spot
      const float a = t3HashS(k * 131U + drop, 3) * T3_TAU, r = sqrtf(t3HashS(k * 131U + drop, 4)) * 0.95f;
      const float y = 1.05f - u * (1.05f - fmaxf(0.0f, L)), cr = xmConeR(y);
      F[k] = { r * cos_approx(a) * cr, y, r * sin_approx(a) * cr };
    }
  }
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p); const FrzV v = frzN(p);
    const T3C glow = usePal ? t3Pal(v.y * 0.9f) : glowC;
    const T3C snowCol = t3Mul(snowW, 0.9f + 0.1f * frzNoise(v.x * 6.0f, v.y * 6.0f + T * 0.3f, v.z * 6.0f));
    if (ph >= fill) {
      const float g = ph - fill;
      if (g < 1.2f) { t3Set(i, t3Lerp(snowCol, snowW, frzTw(p, T, 4.0f))); continue; }   // fully white, glittering
      const float dd = g - (1.2f + t3Hash(p.i * 2741U + cyc * 21U) * 4.5f);   // each pixel flutters away at its own moment
      if (dd < 0.0f) t3Set(i, snowCol);
      else if (dd < 0.35f) t3Set(i, ((int)(dd * 20.0f) & 1) ? snowW : glow);
      else t3Set(i, glow);
      continue;
    }
    const float surf = L + 0.04f * (frzNoise(v.x * 3.0f + cyc, 0.5f, v.z * 3.0f) - 0.5f);
    if (v.y < surf) { t3Set(i, fabsf(v.y - surf) < 0.03f ? snowW : snowCol); continue; }
    T3C c = glow;
    for (int k = 0; k < nF; k++) {
      const float dx = v.x - F[k].x, dy = (v.y - F[k].y) * 2.2f, dz = v.z - F[k].z, dd = dx * dx + dy * dy + dz * dz;
      if (dd < 0.0144f) c = t3Lerp(c, snowW, 1.0f - sqrtf(dd) / 0.12f);
    }
    t3Set(i, c);
  }
}
static const char _data_FX_MODE_3D_CHRISTMAS_SNOW_FILL[] PROGMEM = "3D Christmas Snow Fill@!,Flakes;Glow,Snow;!;1;pal=0,k0=FF9A3C,k1=FFFFFF";

// --- Christmas helpers (Red, Green, Gold color slots) ---
static inline void t3XmasColors(T3C& red, T3C& green, T3C& gold) {
  red = t3C(t3Or(SEGCOLOR(0), 0xDC0A14)); green = t3C(t3Or(SEGCOLOR(1), 0x0AAA28)); gold = t3C(t3Or(SEGCOLOR(2), 0xFFB428));
}
static const T3C T3_WARM = { 255, 235, 190 };

// --- 3D Christmas Magic Wand: a sparkling comet spirals up and leaves red and green behind ---
void mode_3d_christmas_magic_wand(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  T3C red, green, gold; t3XmasColors(red, green, gold);
  const float u = t3Frac(T / 6.0f);
  const int TR = 28;
  float tx[TR], ty[TR], tz[TR]; int nt = 0;
  for (int k = 0; k < TR; k++) {
    const float s = u - k * 0.006f; if (s < 0.0f) break;
    const float y = s * 1.02f, a = s * 7.0f * T3_TAU, r = t3ConeR(y);
    tx[nt] = cos_approx(a) * r; ty[nt] = y; tz[nt] = sin_approx(a) * r; nt++;
  }
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p);
    const T3C mine = t3Hash(p.i * 31U + 5U) < 0.5f ? red : green;
    if (u > 0.85f) {                                   // fade out the magic, then start again
      const float k = (1.0f - u) / 0.15f;
      t3Set(i, t3Sparkle(p, T, 0.15f) ? t3Mul(gold, k + 0.3f) : t3Mul(mine, k));
      continue;
    }
    float best = 0.0f, dh = 9.0f;
    for (int k = 0; k < nt; k++) {
      const float dx = p.x - tx[k], dy = p.y - ty[k], dz = p.z - tz[k], d = sqrtf(dx * dx + dy * dy + dz * dz);
      if (k == 0) dh = d;
      const float v = fmaxf(0.0f, 1.0f - d / 0.06f) * (1.0f - (float)k / TR); if (v > best) best = v;
    }
    if (dh < 0.045f) { t3Set(i, T3_WHITE); continue; }
    T3C c = T3_BLACK;
    if (p.y < u * 1.02f - 0.06f) c = t3Sparkle(p, T, 0.05f) ? T3_WARM : t3Mul(mine, 0.55f);
    t3Set(i, t3Add(c, t3Mul(gold, best)));
  }
}
static const char _data_FX_MODE_3D_CHRISTMAS_MAGIC_WAND[] PROGMEM = "3D Christmas Magic Wand@!;Red,Green,Gold;;1;k0=DC0A14,k1=0AAA28,k2=FFB428";

// --- 3D Christmas Back Glow: a glow starts at the back middle and fills forward, red, green, then gold ---
void mode_3d_christmas_back_glow(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  T3C cols[3]; t3XmasColors(cols[0], cols[1], cols[2]);
  const float P = 6.0f; const uint32_t n = (uint32_t)(T / P); const float t = t3Frac(T / P);
  const T3C now = cols[n % 3], prev = t3Mul(cols[(n + 2) % 3], 0.25f);
  const float by = 0.45f, bz = -t3ConeR(by);
  const float R = t < 0.75f ? 0.03f + powf(t / 0.75f, 1.5f) * 1.2f : 2.0f;
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p);
    const float dy = p.y - by, dz = p.z - bz, d = sqrtf(p.x * p.x + dy * dy + dz * dz);
    T3C c;
    if (fabsf(d - R) < 0.04f) c = t3Sparkle(p, T, 0.5f) ? T3_WHITE : T3_WARM;
    else if (d < R)           c = t3Sparkle(p, T, t > 0.75f ? 0.06f : 0.02f) ? T3_WARM : now;
    else                      c = prev;
    t3Set(i, c);
  }
}
static const char _data_FX_MODE_3D_CHRISTMAS_BACK_GLOW[] PROGMEM = "3D Christmas Back Glow@!;Red,Green,Gold;;1;k0=DC0A14,k1=0AAA28,k2=FFB428";

// --- 3D Christmas North Star: four golden beams fan down from the star and sweep around ---
void mode_3d_christmas_north_star(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  const T3C gold = t3C(t3Or(SEGCOLOR(0), 0xFFB428)), star = t3C(t3Or(SEGCOLOR(1), 0xFFEBBE)), sky = t3C(t3Or(SEGCOLOR(2), 0x04061E));
  const int beams = 2 + SEGMENT.intensity / 64;      // 2..5 beams
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p);
    if (p.y > 0.92f) { t3Set(i, t3Sparkle(p, T, 0.5f) ? T3_WHITE : star); continue; }
    float v = 0.0f;
    for (int k = 0; k < beams; k++) {
      const float b = T * 0.7f + k * T3_TAU / beams;
      float diff = fmodf(p.a - b, T3_TAU);
      if (diff > 3.14159265f) diff -= T3_TAU; else if (diff < -3.14159265f) diff += T3_TAU;
      v = fmaxf(v, t3Clamp(1.0f - fabsf(diff) / (0.15f + (1.0f - p.y) * 0.35f)));
    }
    v *= 0.35f + 0.65f * p.y;
    const T3C base = t3Sparkle(p, T, 0.025f) ? T3C{200, 200, 255} : sky;
    t3Set(i, t3Lerp(base, t3Lerp(gold, T3_WHITE, v * v), v));
  }
}
static const char _data_FX_MODE_3D_CHRISTMAS_NORTH_STAR[] PROGMEM = "3D Christmas North Star@!,Beams;Beams,Star,Sky;;1;k0=FFB428,k1=FFEBBE,k2=04061E";

// --- 3D Christmas Sugarplum: pastel orbs of pink, lavender, teal and gold drift through the tree ---
void mode_3d_christmas_sugarplum(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  static const T3C cols[4] = { {255, 80, 160}, {170, 90, 255}, {0, 200, 190}, {255, 190, 90} };
  const int orbs = 4 + SEGMENT.intensity / 32;       // 4..11 orbs
  const float size = 0.09f + SEGMENT.custom1 / 255.0f * 0.16f;
  float ox[12], oy[12], oz[12];
  for (int k = 0; k < orbs; k++) {
    oy[k] = 0.45f + 0.38f * sin_t(T * 0.3f * (1.0f + k * 0.1f) + k * 1.7f);
    const float rr = t3ConeR(oy[k]) * (0.4f + 0.4f * sin_t(T * 0.2f + k)), a = T * 0.25f * ((k & 1) ? 1.0f : -1.0f) + k * 0.8f;
    ox[k] = cos_approx(a) * rr; oz[k] = sin_approx(a) * rr;
  }
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p);
    if (t3Sparkle(p, T, 0.015f)) { t3Set(i, T3_WHITE); continue; }
    T3C c = { 10, 4, 16 };
    for (int k = 0; k < orbs; k++) {
      const float dx = p.x - ox[k], dy = p.y - oy[k], dz = p.z - oz[k];
      float f = 1.0f - sqrtf(dx * dx + dy * dy + dz * dz) / size; if (f <= 0.0f) continue;
      c = t3Add(c, t3Mul(cols[k & 3], f * f));
    }
    t3Set(i, c);
  }
}
static const char _data_FX_MODE_3D_CHRISTMAS_SUGARPLUM[] PROGMEM = "3D Christmas Sugarplum@!,Orbs,Orb size;;;1;";

// --- 3D Christmas Hearth: cozy firelight flickers up from the bottom with embers floating up ---
void mode_3d_christmas_hearth(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  const float height = 0.75f + SEGMENT.intensity / 255.0f * 0.5f;
  const T3C ember = { 255, 200, 80 }, red = { 200, 20, 0 }, flame = { 255, 190, 40 };
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p);
    if (p.y > 0.2f && t3Frac(p.y * 5.0f - T * 0.8f + t3Hash(p.i * 13U + 3U) * 7.0f) < 0.025f) { t3Set(i, ember); continue; }
    const float n = sin_t(p.x * 9.0f + T * 1.3f) + sin_t(p.y * 7.0f - T * 2.2f) + sin_t(p.z * 9.0f - T * 1.1f) + sin_t((p.x + p.z) * 6.0f + p.y * 5.0f - T * 1.7f);
    const float v = t3Clamp(n * 0.18f + height - p.y * 1.05f);
    t3Set(i, v < 0.5f ? t3Mul(red, v * 2.0f) : t3Lerp(red, flame, (v - 0.5f) * 2.0f));
  }
}
static const char _data_FX_MODE_3D_CHRISTMAS_HEARTH[] PROGMEM = "3D Christmas Hearth@!,Flame hgt;;;1;";

// AI: below section was generated by an AI
/*
 * USA effects (Veterans Day, Memorial Day, Fourth of July) for the mapped pine tree.
 * Both run on the camera pixel map through the t3 helpers above (x = right from the street,
 * y = height 0..1, z = toward the street, p.a = angle around the trunk, pi/2 = street side).
 * Color slots: Red, White, Blue. Speed: 128 = the speed shown in the browser preview.
 */
#include <algorithm>

static constexpr float USA_HALF_PI_F = 1.5707963f;
static inline float usaSpeed() { return 0.25f + SEGMENT.speed * (1.5f / 255.0f); }   // 0.25x .. 1.75x, 1.0x at 128
static inline void usaColors(T3C& red, T3C& white, T3C& blue) {
  red = t3C(t3Or(SEGCOLOR(0), 0xFF080F)); white = t3C(t3Or(SEGCOLOR(1), 0xFFEDD9)); blue = t3C(t3Or(SEGCOLOR(2), 0x0A24FF));
}
static inline float usaSm(float k) { k = t3Clamp(k); return k * k * (3.0f - 2.0f * k); }
// random chance per frame: true with probability rate*dt
static inline bool usaChance(float rate, float dt) { return hw_random16() < (uint32_t)(t3Clamp(rate * dt) * 65535.0f); }

// --- USA Waving Flag: red and white stripes ripple around the tree, with a starry blue field on the street side ---
struct UsaFlagState { uint32_t last; float tt; };   // followed by one glitter byte per light
void mode_usa_waving_flag(void) {
  const uint16_t len = SEGLEN;
  if (!SEGENV.allocateData(sizeof(UsaFlagState) + len)) { mode_static(); return; }
  UsaFlagState* st = reinterpret_cast<UsaFlagState*>(SEGENV.data);
  uint8_t* spark = SEGENV.data + sizeof(UsaFlagState);
  if (SEGENV.call == 0) { st->last = strip.now; st->tt = 0.0f; }
  uint32_t d = strip.now - st->last; if (d > 60) d = 60; st->last = strip.now;
  const float dt = d * 0.001f * usaSpeed();
  st->tt += dt; if (st->tt > 3600.0f) st->tt -= 3600.0f;
  const float T = st->tt;
  T3C red, white, blue; usaColors(red, white, blue);
  const float glitter = SEGMENT.intensity * (0.16f / 255.0f);                // Intensity: glitter amount (default 0.08/s per light)
  const float wave = 0.01f + SEGMENT.custom1 * (0.05f / 255.0f);             // Wave height (default 0.035)
  const float field = 0.6f + SEGMENT.custom2 * (0.8f / 255.0f);              // Star field width around the street side (radians, default 1.0)
  T3P p;
  for (int i = 0; i < len; i++) {
    t3Point(i, p);
    const float ph = p.a * 2.0f - T * 2.2f + p.y * 7.0f;
    const float yy = p.y + wave * sin_approx(ph);
    const float rip = 0.7f + 0.3f * sin_approx(ph + 1.2f);
    float da = p.a - USA_HALF_PI_F; while (da > 3.14159265f) da -= T3_TAU; while (da < -3.14159265f) da += T3_TAU;
    T3C c;
    if (yy > 0.55f && fabsf(da) < field) {                                   // blue field with twinkling white stars
      c = blue;
      if (t3Hash((uint32_t)i * 1373U + 11U) > 0.78f) c = t3Lerp(blue, white, 0.55f + 0.45f * sin_approx(T * 3.0f + i));
    } else {
      const int band = (int)floorf(yy * 13.0f);
      c = (band & 1) ? white : red;
    }
    c = t3Mul(c, rip);
    if (usaChance(glitter, dt)) spark[i] = 255;
    if (spark[i]) {
      c = t3Add(c, t3Mul(T3_WHITE, spark[i] / 255.0f));
      spark[i] = (uint8_t)(spark[i] * expf(-7.0f * dt));
    }
    t3Set(i, c);
  }
}
static const char _data_FX_MODE_USA_WAVING_FLAG[] PROGMEM = "USA Waving Flag@!,Glit,Wave hgt,Star field;Red,White,Blue;;1;k0=FF080F,k1=FFEDD9,k2=0A24FF";

// --- USA Halo Drop ---
// Each round picks a random direction (as seen from the street). Red falls in from that edge as a band and lands on
// the far side, white falls and stacks on it, blue fills the rest; each has a hot leading edge in its own color.
// The bands slide into each other's places twice, blending into random red/white/blue on the final pass. A thin level
// yellow band fades in around the tree, the mixed lights sparkle away one by one, the yellow band fades, and it repeats.
// White star sparkles run the whole time (a calm fairy twinkle while the yellow band is on).
struct UsaHaloState {
  uint32_t last; float tt, t0;
  uint32_t cyc;                  // round counter (seeds the per-light random colors and timings)
  float q1, q2;                  // band edges (axis position of the 1/3 and 2/3 light counts)
  uint8_t bandH, bandT, bandE;   // slider values the yellow band was built with
  bool bandOk;
};
// per-light arrays after the header: sv (u16 axis position), rank (u16), fairy age (u16 ms), star (u8), spark (u8), band (u8)
static constexpr size_t USA_HALO_PER_PX = 2 + 2 + 2 + 1 + 1 + 1;
static constexpr uint16_t USA_FAIRY_IDLE = 0xFFFF;

static inline float usaMedianY(int i, int E, int len) {        // median height of the strand around light i (smooths wrap wobble)
  float w[17] = {0}; int n = 0; T3P q;
  for (int j = i - E; j <= i + E; j++) if (j >= 0 && j < len) { t3Point(j, q); float v = q.y; int k = n++; while (k > 0 && w[k - 1] > v) { w[k] = w[k - 1]; k--; } w[k] = v; }
  return w[n >> 1];
}
// builds the yellow band: the lights whose smoothed height is closest to the chosen height, then cleans the edges
// by filling short gaps and dropping short stray pieces along the strand
static void usaBuildBand(uint8_t* band, int len, float yc, int cnt, int E) {
  uint16_t hist[256] = {0};
  constexpr float RANGE = 0.6f;
  for (int i = 0; i < len; i++) { const float dd = fabsf(usaMedianY(i, E, len) - yc); hist[dd >= RANGE ? 255 : (int)(dd * (255.0f / RANGE))]++; }
  int acc = 0, bin = 255;
  for (int b = 0; b < 256; b++) { acc += hist[b]; if (acc >= cnt) { bin = b; break; } }
  const float hw = (bin + 1) * (RANGE / 255.0f);
  for (int i = 0; i < len; i++) band[i] = fabsf(usaMedianY(i, E, len) - yc) < hw ? 1 : 0;
  for (int pass = 0; pass < 2; pass++) {
    const uint8_t want = pass == 0 ? 0 : 1;                       // first fill short gaps, then drop short pieces
    int s = 0;
    for (int i = 1; i <= len; i++) {
      if (i == len || band[i] != band[s]) {
        if (band[s] == want && i - s <= E && (want == 1 || (s > 0 && i < len))) for (int k = s; k < i; k++) band[k] = 1 - want;
        s = i;
      }
    }
  }
}
// starts a round: new random direction across the tree (mostly in the plane seen from the street), axis positions
// smoothed along the strand so band edges stay clean, and each light's rank along the axis (equal thirds by count)
static void usaHaloNewRound(UsaHaloState* st, uint16_t* sv, uint16_t* rank, uint16_t* tmp, int len) {
  const float th = hw_random16() * (T3_TAU / 65536.0f), zz = (hw_random16() / 65535.0f - 0.5f) * 0.3f;
  float dx = cos_approx(th), dy = sin_approx(th), dz = zz; const float l = sqrtf(dx * dx + dy * dy + dz * dz); dx /= l; dy /= l; dz /= l;
  T3P p; float mn = 1e9f, mx = -1e9f;
  for (int i = 0; i < len; i++) { t3Point(i, p); const float v = p.x * dx + (p.y - 0.5f) * dy + p.z * dz; mn = fminf(mn, v); mx = fmaxf(mx, v); }
  const float inv = mx > mn ? 1.0f / (mx - mn) : 1.0f;
  for (int i = 0; i < len; i++) { t3Point(i, p); tmp[i] = (uint16_t)(t3Clamp((p.x * dx + (p.y - 0.5f) * dy + p.z * dz - mn) * inv) * 65535.0f); }
  for (int i = 0; i < len; i++) {                                  // 7-light median along the strand, blended 3:1 with the raw value
    uint16_t w[7]; int n = 0;
    for (int j = i - 3; j <= i + 3; j++) if (j >= 0 && j < len) { uint16_t v = tmp[j]; int k = n++; while (k > 0 && w[k - 1] > v) { w[k] = w[k - 1]; k--; } w[k] = v; }
    sv[i] = (uint16_t)((w[n >> 1] * 3U + tmp[i]) >> 2);
  }
  for (int i = 0; i < len; i++) tmp[i] = i;
  std::sort(tmp, tmp + len, [sv](uint16_t a, uint16_t b) { return sv[a] < sv[b]; });
  for (int k = 0; k < len; k++) rank[tmp[k]] = k;
  st->q1 = sv[tmp[len / 3]] / 65535.0f; st->q2 = sv[tmp[(2 * len) / 3]] / 65535.0f;
}

void mode_usa_halo_drop(void) {
  const uint16_t len = SEGLEN;
  if (len < 3 || !SEGENV.allocateData(sizeof(UsaHaloState) + len * USA_HALO_PER_PX)) { mode_static(); return; }
  UsaHaloState* st = reinterpret_cast<UsaHaloState*>(SEGENV.data);
  uint16_t* sv = reinterpret_cast<uint16_t*>(SEGENV.data + sizeof(UsaHaloState));
  uint16_t* rank = sv + len;
  uint16_t* fairy = rank + len;
  uint8_t* star = reinterpret_cast<uint8_t*>(fairy + len);
  uint8_t* spark = star + len;
  uint8_t* band = spark + len;

  // timeline (seconds at speed 128)
  constexpr float INTRO = 1.5f, FALL = 2.2f, GAP = 0.35f, DROP = 3.0f * (FALL + GAP), STAR = 1.6f, H2 = 3.5f, F = 5.0f, BO = 2.0f, SO = 2.0f;
  const float CYC = 8.0f + SEGMENT.custom2 * (22.0f / 255.0f);              // Slide time (default 18 s for both passes)
  const float END = INTRO + DROP + STAR + CYC + H2 + F + BO + SO;

  if (SEGENV.call == 0) {
    st->last = strip.now; st->tt = 0.0f; st->t0 = 0.0f; st->cyc = hw_random16(); st->bandOk = false;
    for (int i = 0; i < len; i++) fairy[i] = USA_FAIRY_IDLE;
    usaHaloNewRound(st, sv, rank, fairy, len);
    for (int i = 0; i < len; i++) fairy[i] = USA_FAIRY_IDLE;
  }
  uint32_t d = strip.now - st->last; if (d > 60) d = 60; st->last = strip.now;
  const float dt = d * 0.001f * usaSpeed();
  st->tt += dt;
  float tau = st->tt - st->t0;
  if (tau > END) {                                                           // next round
    st->t0 = st->tt; tau = 0.0f; st->cyc++;
    usaHaloNewRound(st, sv, rank, fairy, len);
    for (int i = 0; i < len; i++) { fairy[i] = USA_FAIRY_IDLE; spark[i] = 0; }
  }
  if (st->tt > 3000.0f) { st->tt -= 2000.0f; st->t0 -= 2000.0f; }

  // yellow band sliders: Intensity = height (25..65%), Custom 1 = thickness (50..260 lights), Custom 3 = edge cleanup (1..8)
  const uint8_t bh = SEGMENT.intensity, bth = SEGMENT.custom1, be = SEGMENT.custom3;
  if (!st->bandOk || bh != st->bandH || bth != st->bandT || be != st->bandE) {
    const float yc = 0.25f + bh * (0.40f / 255.0f);
    const int cnt = 50 + (bth * 210) / 255, E = 1 + (be * 7) / 31;
    usaBuildBand(band, len, yc, cnt < len ? cnt : len - 1, E);
    st->bandH = bh; st->bandT = bth; st->bandE = be; st->bandOk = true;
  }

  T3C red, white, blue; usaColors(red, white, blue);
  const T3C yellow = { 255, 184, 0 }, fairyC = { 255, 230, 180 };
  const T3C C[3] = { blue, white, red };                                    // by rank: start edge = blue ... far edge = red
  const T3C RW[3] = { red, white, blue };
  auto secOf = [](float r) { const int s = (int)(r * 3.0f); return s > 2 ? 2 : s; };
  const float invLen = 1.0f / len;
  const uint32_t cyc = st->cyc;
  auto rcOf = [cyc](int i) { return (int)(t3Hash((uint32_t)i * 2654435761U + cyc * 97U) * 3.0f) % 3; };   // random mixed color
  auto ftOf = [cyc](int i) { return t3Hash((uint32_t)i * 40503U + cyc * 7919U + 5U); };                   // when it sparkles away
  auto btOf = [cyc](int i) { return t3Hash((uint32_t)i * 69069U + cyc * 31337U + 9U); };                  // when it blends

  float starRate = 0.2f, bk = 0.0f;                                          // star sparkles per light per second, yellow band strength
  T3P p;
  if (tau < INTRO) {
    for (int i = 0; i < len; i++) t3Set(i, T3_BLACK);
  } else if (tau < INTRO + DROP) {                                           // red, white, blue fall in and stack
    const float t = tau - INTRO;
    const int k = t / (FALL + GAP) > 2.0f ? 2 : (int)(t / (FALL + GAP));
    const float tk = t - k * (FALL + GAP), u = t3Clamp(tk / FALL);
    const float top = k == 0 ? 1.0f : (k == 1 ? st->q2 : st->q1);
    const float th = k == 0 ? 1.0f - st->q2 : (k == 1 ? st->q2 - st->q1 : st->q1);
    const T3C col = k == 0 ? red : (k == 1 ? white : blue);
    const T3C hot = k == 1 ? T3_WHITE : t3Lerp(col, T3_WHITE, 0.3f);
    const float lead = top * powf(u, 1.6f) + 0.004f, fin = t3Clamp(tk / 0.5f);
    const bool landing = u >= 1.0f && tk - FALL < 0.3f;
    starRate = 0.4f;
    for (int i = 0; i < len; i++) {
      t3Point(i, p);
      const float v = sv[i] / 65535.0f, ld = lead + 0.02f * sin_approx(p.a + st->tt * 3.0f);
      T3C c = T3_BLACK; float kk = 0.9f;
      if (v >= top) c = C[secOf(rank[i] * invLen)];
      else if (v <= ld && v > ld - th) {
        c = col; kk = 0.9f * fin;
        if (ld - v < 0.035f) { c = hot; kk = 1.6f * fin; if (usaChance(0.3f * fin / fmaxf(dt, 0.001f), dt)) spark[i] = 255; }
      }
      if (landing && fabsf(v - top) < 0.02f) { c = hot; kk = 1.6f; }
      c = t3Mul(c, kk);
      if (spark[i]) { c = t3Add(c, t3Mul(hot, spark[i] * (0.8f / 255.0f))); spark[i] = (uint8_t)(spark[i] * expf(-8.0f * dt)); }
      t3Set(i, c);
    }
  } else {
    float x = tau - INTRO - DROP;
    if (x < STAR + CYC) {                                                    // bands slide into each other's places twice, blending on the last pass
      float q = 0.0f, o = 0.0f;
      if (x > STAR) { q = t3Clamp((x - STAR) / CYC); o = 1.0f - cos_approx(3.14159265f * q); }
      starRate = 0.4f;
      for (int i = 0; i < len; i++) {
        float rr = rank[i] * invLen - o; rr -= floorf(rr);
        const float kb = t3Clamp(((q - 0.5f) * 2.0f - btOf(i) * 0.85f) / 0.15f);
        t3Set(i, t3Mul(t3Lerp(C[secOf(rr)], RW[rcOf(i)], kb), 0.88f));
      }
    } else if ((x -= STAR + CYC) < H2) {                                     // hold the mix, yellow band fades in at the end
      bk = usaSm((x - (H2 - 1.6f)) / 1.5f); starRate = 0.4f;
      for (int i = 0; i < len; i++) t3Set(i, t3Mul(RW[rcOf(i)], 0.88f));
    } else {                                                                 // mixed lights sparkle away one by one
      x -= H2;
      bk = x < F ? 1.0f : usaSm(1.0f - (x - F) / BO);
      if (x > F + BO) bk = 0.0f;
      starRate = x < F ? 0.4f - 0.2f * x / F : 0.2f;
      for (int i = 0; i < len; i++) {
        const T3C c = RW[rcOf(i)];
        const float ft = ftOf(i) * F * 0.9f, g = x - ft;
        if (g < 0.0f) {
          const float ramp = ft > 0.0f ? t3Clamp(x / ft) : 1.0f;
          T3C o = t3Mul(c, 0.88f);
          if (usaChance(0.6f + 3.0f * ramp, dt)) spark[i] = 255;
          if (spark[i]) { o = t3Add(o, t3Mul(c, spark[i] * (0.7f / 255.0f))); spark[i] = (uint8_t)(spark[i] * expf(-6.0f * dt)); }
          t3Set(i, o);
        } else t3Set(i, t3Mul(c, 0.88f * expf(-g * 8.0f)));
      }
    }
  }

  // yellow band over everything, then bright star sparkles (or the calm fairy twinkle while the band is on)
  const float sRate = starRate * (1.0f - bk), fRate = (tau < INTRO + DROP + STAR + CYC + H2 ? 0.16f : starRate * 0.4f) * bk;
  const float decay = expf(-3.0f * dt);
  const uint16_t dms = (uint16_t)(dt * 1000.0f);
  for (int i = 0; i < len; i++) {
    uint32_t px = SEGMENT.getPixelColor(i);
    T3C c = t3C(px);
    if (bk > 0.0f && band[i]) c = t3Lerp(c, yellow, bk);
    if (usaChance(sRate, dt)) star[i] = 255;
    if (star[i]) { c = t3Add(c, t3Mul(T3_WHITE, star[i] / 255.0f)); star[i] = (uint8_t)(star[i] * decay); }
    if (fairy[i] == USA_FAIRY_IDLE) { if (usaChance(fRate, dt)) fairy[i] = 0; }
    if (fairy[i] != USA_FAIRY_IDLE) {
      const float e = sin_approx(3.14159265f * fairy[i] / 1800.0f);
      c = t3Add(c, t3Mul(fairyC, 0.5f * e * e));
      const uint32_t na = (uint32_t)fairy[i] + dms; fairy[i] = na >= 1800 ? USA_FAIRY_IDLE : (uint16_t)na;
    }
    t3Set(i, c);
  }
}
static const char _data_FX_MODE_USA_HALO_DROP[] PROGMEM = "USA Halo Drop@!,Band hgt,Band thick,Slide time,Edge clean;Red,White,Blue;;1;ix=115,c1=121,c2=116,c3=23,k0=FF080F,k1=FFEDD9,k2=0A24FF";

// AI: below section was generated by an AI
// --- 3D Wave effects: color rolls down the tree from the top, using the pixel map ---
// Time is scaled so the default Speed matches the browser preview.
static constexpr float WV_TS = 0.625f;
// Colors: with the Default palette the waves cycle smoothly through Color 1 -> 2 -> 3;
// pick any other palette and they use that palette instead.
static inline T3C wvPal(float u) {
  if (SEGMENT.palette != 0) return t3Pal(u);
  const float f = t3Frac(u) * 3.0f; const int k = (int)f; const float t = f - k;
  const T3C c[3] = { t3C(SEGCOLOR(0)), t3C(SEGCOLOR(1)), t3C(SEGCOLOR(2)) };
  return t3Lerp(c[k % 3], c[(k + 1) % 3], t);
}

// --- 3D Wave Roll: bands of color roll down like ocean swells, white glints on each crest ---
void mode_3d_wave_roll(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  T *= WV_TS;
  const float bands = 1.5f + SEGMENT.intensity / 255.0f * 3.0f;              // Intensity: waves on the tree
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p); const float d = 1.0f - p.y;
    const float ph = d * bands + 0.12f * sin_t(p.a * 2.0f + T * 0.7f) + 0.06f * sin_t(p.a * 3.0f - T * 0.5f) - T * 0.6f;
    const float cr = 0.5f + 0.5f * cos_t(T3_TAU * ph);
    T3C c = t3Mul(wvPal(ph * 0.18f), 0.18f + 0.82f * cr * cr);
    if (cr > 0.85f) c = t3Lerp(c, T3_WHITE, frzTw(p, T, 3.0f) * 0.9f);
    t3Set(i, c);
  }
}
static const char _data_FX_MODE_3D_WAVE_ROLL[] PROGMEM = "3D Wave Roll@!,Waves on tree;C1,C2,C3;!;1;pal=0,k0=0040FF,k1=FF00A0,k2=FF6000";

// --- 3D Wave Pour: a new color pours from several random spots at the top, spreads around and meets, then the next color pours over ---
void mode_3d_wave_pour(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  T *= WV_TS;
  const int n = 2 + (int)roundf(SEGMENT.intensity / 255.0f * 3.0f);         // Intensity: number of streams (2..5)
  const float Tc = 7.0f; const uint32_t id = (uint32_t)(T / Tc); const float ph = t3Frac(T / Tc);
  float th[5];
  for (int k = 0; k < n; k++) th[k] = t3HashS(id, 13 + k) * T3_TAU + k * T3_TAU / n;
  const float F = frzSmooth(0.0f, 0.85f, ph) * 2.0f;                          // how far the pour has run
  const float step = SEGMENT.palette != 0 ? 0.27f : 1.0f / 3.0f;            // own colors: each pour is the next color
  const T3C cNew = wvPal((float)id * step), cOld = t3Mul(wvPal(((float)id - 1.0f) * step), 0.85f);
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p); const float d = 1.0f - p.y, r = sqrtf(p.x * p.x + p.z * p.z);
    float arr = 9.0f;
    for (int k = 0; k < n; k++) arr = fminf(arr, d + r * fabsf(frzAngDiff(p.a, th[k])) * 1.5f);
    if (arr < F) {
      T3C c = t3Mul(cNew, 0.78f + 0.22f * sin_t(arr * 24.0f - T * 7.0f + p.i * 0.3f));   // flowing texture
      if (F - arr < 0.07f && ph < 0.85f) c = t3Lerp(c, T3_WHITE, 0.35f + 0.65f * frzTw(p, T, 6.0f));   // glittering edge
      t3Set(i, c);
    } else t3Set(i, cOld);
  }
}
static const char _data_FX_MODE_3D_WAVE_POUR[] PROGMEM = "3D Wave Pour@!,Streams;C1,C2,C3;!;1;pal=0,k0=0040FF,k1=FF00A0,k2=FF6000";

// --- 3D Wave Breakers: tilted waves break down the tree one after another, white foam sparkling on the front ---
void mode_3d_wave_breakers(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  T *= WV_TS;
  const float gap = 0.35f + SEGMENT.intensity / 255.0f * 0.6f, spd = 0.32f;  // Intensity: space between waves
  const int kmax = (int)floorf(T * spd / gap) + 1;
  float sn[6], cs[6];
  for (int j = 0; j < 6; j++) { const float th = t3Hash((uint32_t)(kmax - j) * 31U + 5U) * T3_TAU; sn[j] = sin_t(th); cs[j] = cos_t(th); }
  const T3C base = t3Mul(wvPal(T * 0.01f), 0.06f);
  const float step = SEGMENT.palette != 0 ? 0.31f : 1.0f / 3.0f;            // own colors: each wave is the next color
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p); const float d = 1.0f - p.y, nx = p.x * FRZ_INV_R, nz = p.z * FRZ_INV_R;
    T3C c = base;
    for (int j = 0; j < 6; j++) {
      const int k = kmax - j;
      const float u = d + 0.22f * (nx * sn[j] + nz * cs[j]) + 0.25f;
      const float del = (T * spd - k * gap) - u;
      if (del < -0.05f) continue;                                             // this wave hasn't reached here yet
      if (del < 0.03f) { c = t3Lerp(t3Mul(wvPal(k * step), 0.6f), T3_WHITE, 0.45f + 0.55f * frzTw(p, T, 7.0f)); break; }   // foam
      c = t3Add(c, t3Mul(wvPal(k * step + del * 0.4f), expf(-del * 3.2f)));
      break;
    }
    t3Set(i, c);
  }
}
static const char _data_FX_MODE_3D_WAVE_BREAKERS[] PROGMEM = "3D Wave Breakers@!,Wave space;C1,C2,C3;!;1;pal=0,k0=0040FF,k1=FF00A0,k2=FF6000";

// --- 3D Wave Ocean Swirl: wide bands flow down the tree, churning and curling as they go ---
void mode_3d_wave_ocean_swirl(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  T *= WV_TS;
  const float turb = 0.3f + SEGMENT.intensity / 255.0f * 1.6f;               // Intensity: turbulence
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p); const float d = 1.0f - p.y;
    const float nz = frzNoise(p.x * FRZ_INV_R * 1.4f + 3.0f, p.y * 2.6f + T * 0.35f, p.z * FRZ_INV_R * 1.4f);
    const float ph = d * 1.8f + (nz - 0.5f) * turb - T * 0.3f;
    const float cr = 0.5f + 0.5f * cos_t(T3_TAU * ph);
    T3C c = t3Mul(wvPal(ph * 0.5f), 0.3f + 0.7f * powf(cr, 1.4f));
    c = t3Lerp(c, T3_WHITE, frzTw(p, T, 1.5f) * 0.7f);
    t3Set(i, c);
  }
}
static const char _data_FX_MODE_3D_WAVE_OCEAN_SWIRL[] PROGMEM = "3D Wave Ocean Swirl@!,Turb;C1,C2,C3;!;1;pal=0,k0=0040FF,k1=FF00A0,k2=FF6000";

// AI: below section was generated by an AI
// --- Thanksgiving effects (named "TG"), using the pixel map ---
// Colors: with the Default palette they use Color 1 / 2 / 3; pick any other palette and they use that instead.
static constexpr float TG_TS = 0.625f;                                   // default Speed matches the browser preview
static const T3C TG_AMBER = { 255, 135, 38 };
static inline T3C tgLeafCol(float h) {                                   // a leaf color: one of the 3 slots, or anywhere on the palette
  return SEGMENT.palette != 0 ? wvPal(h) : wvPal(floorf(h * 3.0f) / 3.0f);
}

// --- TG Falling Leaves: leaves tumble down a warm tree, pile up from the base, then a gust blows the pile away ---
void mode_tg_falling_leaves(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  T *= TG_TS;
  const int nL = 10 + (SEGMENT.intensity * 40) / 255;                    // Intensity: leaves in the air (10..50)
  const float glow = SEGMENT.custom1 / 255.0f * 0.5f;                    // Custom 1: background glow
  const float Lmax = 0.15f + SEGMENT.custom2 / 255.0f * 0.75f;            // Custom 2: pile height before the gust
  const float sway = SEGMENT.custom3 / 31.0f * 1.2f;                     // Custom 3: side-to-side drift
  const bool gustSpark = SEGMENT.check1;                                 // Check 1: leaves sparkle as they blow away
  const float fill = 18.0f, hold = 1.0f, gustT = 3.0f, C = fill + hold + gustT + 1.0f;
  const uint32_t cyc = (uint32_t)(T / C); const float ph = fmodf(T, C);
  const float L = ph < fill ? ph / fill * Lmax : Lmax;
  const float ga = t3HashS(cyc, 7) * T3_TAU, gs = sin_t(ga), gc = cos_t(ga);
  const float g = (ph - fill - hold) / gustT * 1.25f;                    // gust front, 0..1.25 while blowing
  const T3C bg = t3Mul(TG_AMBER, glow);
  struct Leaf { float x, y, z; T3C c; };
  Leaf lf[50];
  if (ph < fill) {
    for (int k = 0; k < nL; k++) {
      const float sp = 0.18f + 0.14f * t3HashS(k, 1), w = T * sp / 1.05f + t3HashS(k, 2), u = t3Frac(w);
      const uint32_t drop = (uint32_t)w;                                  // each fall picks a new spot and color
      const float a = t3HashS(k * 131U + drop, 3) * T3_TAU + sway * sin_t(T * 1.6f + k * 1.3f);
      const float y = 1.05f - u * (1.05f - L), r = t3ConeR(y) * (0.85f + 0.15f * t3HashS(k * 131U + drop, 4));
      lf[k] = { cos_t(a) * r, y, sin_t(a) * r, tgLeafCol(t3HashS(k * 131U + drop, 5)) };
    }
  }
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p);
    const float nx = p.x * FRZ_INV_R, nz = p.z * FRZ_INV_R;
    const float surf = L + 0.035f * (frzNoise(nx * 3.0f + cyc, 0.5f, nz * 3.0f) - 0.5f);
    const T3C pileC = tgLeafCol(t3Hash(p.i * 977U + cyc * 13U));
    T3C c = bg;
    if (p.y < surf) {
      if (g < 0.0f) {                                                     // the pile
        c = t3Mul(pileC, 0.65f + 0.35f * frzNoise(nx * 5.0f, p.y * 9.0f, nz * 5.0f));
      } else {
        const float s = 0.5f - 0.5f * (nx * gs + nz * gc) + 0.12f * t3Hash(p.i * 613U + cyc);   // 0 = side the gust comes from
        if (s > g) c = t3Mul(pileC, 0.65f + 0.35f * frzNoise(nx * 5.0f, p.y * 9.0f, nz * 5.0f));
        else if (g - s < 0.12f) c = gustSpark ? t3Lerp(pileC, T3_WHITE, frzTw(p, T, 8.0f) * 0.8f) : t3Mul(pileC, (0.12f - (g - s)) / 0.12f);
      }
    } else if (ph < fill) {
      for (int k = 0; k < nL; k++) {                                      // leaves in the air
        const float dx = p.x - lf[k].x, dy = (p.y - lf[k].y) * 1.6f, dz = p.z - lf[k].z, dd = dx * dx + dy * dy + dz * dz;
        if (dd < 0.0025f) { c = t3Lerp(c, lf[k].c, 1.0f - sqrtf(dd) / 0.05f); break; }
      }
    }
    t3Set(i, c);
  }
}
static const char _data_FX_MODE_TG_FALLING_LEAVES[] PROGMEM = "TG Falling Leaves@!,Leaves,Bg glow,Pile hgt,Sway,Gust sprk;Leaf 1,Leaf 2,Leaf 3;!;1;c1=110,o1=1,pal=0,k0=D2140A,k1=FF5A00,k2=FFA50F";

// --- TG Gratitude Glow: the whole tree breathes slowly through the harvest colors, with soft glitter ---
void mode_tg_gratitude_glow(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  T *= TG_TS;
  const float density = SEGMENT.intensity / 255.0f;                     // Intensity: glitter amount
  const float depth = SEGMENT.custom1 / 255.0f * 0.85f;                   // Custom 1: breathing depth
  const float rate = 0.3f + SEGMENT.custom2 / 255.0f * 1.8f;              // Custom 2: breathing rate
  const float spread = SEGMENT.custom3 / 31.0f * 0.5f;                    // Custom 3: colors spread up the tree
  const T3C glit = SEGMENT.check1 ? T3_WHITE : T3C{ 255, 170, 30 };      // Check 1: white glitter instead of gold
  const float b = 1.0f - depth * (0.5f - 0.5f * sin_t(T * rate));
  const float u0 = T / 18.0f;                                             // one trip through the colors
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p);
    T3C c = t3Mul(wvPal(u0 - p.y * spread), b * (0.85f + 0.15f * p.y));
    if (t3Hash(p.i * 4049U + 11U) < density) c = t3Lerp(c, glit, frzTw(p, T, 2.5f));
    t3Set(i, c);
  }
}
static const char _data_FX_MODE_TG_GRATITUDE_GLOW[] PROGMEM = "TG Gratitude Glow@!,Glit,Breath depth,Breath rate,Color spread,White glit;Cranberry,Pumpkin,Gold;!;1;ix=60,c1=140,c2=80,c3=10,pal=0,k0=96061F,k1=FF5500,k2=FFA50F";

// AI: below section was generated by an AI
// --- Fall to Christmas effects (named "Fall2Xmas"), using the pixel map ---
// Each one plays fall, changes into Christmas, holds, then fades back to fall and repeats.
// Christmas colors come from Color 1 / 2 / 3. The fall colors are a built-in harvest set
// (rust, pumpkin, gold); pick any palette other than Default and the fall colors use it instead.
// Custom 1 (Season length) stretches or shortens the whole loop.
static constexpr float F2_TS = 0.625f;                                    // default Speed matches the browser preview
static const T3C F2_RUST = { 150, 38, 4 }, F2_PUMPKIN = { 255, 90, 0 }, F2_GOLD = { 255, 165, 15 };
static const T3C F2_PINE = { 0, 34, 8 }, F2_WARM = { 255, 150, 60 }, F2_STAR = { 255, 225, 160 };
static inline T3C f2Fall(float h) {                                       // a fall color: harvest set, or the palette
  if (SEGMENT.palette != 0) return t3Pal(h);
  const float f = t3Frac(h) * 3.0f; const int k = (int)f; const float t = f - k;
  const T3C c[3] = { F2_RUST, F2_PUMPKIN, F2_GOLD };
  return t3Lerp(c[k % 3], c[(k + 1) % 3], t);
}
static inline T3C f2Xmas(uint32_t k) { return t3C(SEGCOLOR(k % 3)); }
struct F2S { float s; bool back; uint32_t cyc; };                         // s: 0 = fall .. 1 = Christmas
static F2S f2Season(float T) {
  const float k = 0.5f + SEGMENT.custom1 / 255.0f * 2.0f;
  const float F = 8.0f * k, Ch = 14.0f * k, X = 22.0f * k, B = 5.0f * k, C = F + Ch + X + B;
  F2S r; r.cyc = (uint32_t)(T / C); r.back = false;
  const float ph = fmodf(T, C);
  if (ph < F) r.s = 0.0f;
  else if (ph < F + Ch) r.s = (ph - F) / Ch;
  else if (ph < F + Ch + X) r.s = 1.0f;
  else { r.s = 1.0f - (ph - F - Ch - X) / B; r.back = true; }
  return r;
}
// harvest foliage glow that slowly drifts
static inline T3C f2Foliage(const T3P& p, float T, float lvl) {
  const float nx = p.x * FRZ_INV_R, nz = p.z * FRZ_INV_R;
  const float n = frzNoise(nx * 2.5f, p.y * 4.0f + T * 0.06f, nz * 2.5f);
  return t3Mul(f2Fall(n * 1.4f + 0.1f), lvl * (0.6f + 0.4f * n));
}

// --- Fall2Xmas Leaf to Snow: falling leaves turn into snowflakes as Christmas takes over the tree from the top down ---
void mode_f2x_leaf_to_snow(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  T *= F2_TS;
  const F2S S = f2Season(T);
  const int nP = 10 + (SEGMENT.intensity * 40) / 255;                    // Intensity: leaves / flakes in the air
  const float bulbs = SEGMENT.custom2 / 255.0f * 0.45f;                  // Custom 2: how many Christmas bulbs
  const float sway = SEGMENT.custom3 / 31.0f * 1.2f;                     // Custom 3: side-to-side drift
  const bool cap = SEGMENT.check1;                                       // Check 1: snow sparkles gather near the top
  struct Pt { float x, y, z, r2; T3C c; };
  Pt pt[50];
  for (int k = 0; k < nP; k++) {
    const float sp = 0.16f + 0.14f * t3HashS(k, 1), w = T * sp / 1.1f + t3HashS(k, 2), u = t3Frac(w);
    const uint32_t drop = (uint32_t)w;
    const bool snow = t3HashS(k * 131U + drop, 6) < S.s;                 // more snow the further into Christmas
    const float sw = snow ? sway * 0.35f : sway;
    const float a = t3HashS(k * 131U + drop, 3) * T3_TAU + sw * sin_t(T * 1.6f + k * 1.3f);
    const float y = 1.05f - u * 1.12f, r = t3ConeR(y < 0.0f ? 0.0f : y) * (0.85f + 0.15f * t3HashS(k * 131U + drop, 4));
    pt[k] = { cos_t(a) * r, y, sin_t(a) * r, snow ? 0.0016f : 0.0025f, snow ? T3_WHITE : f2Fall(t3HashS(k * 131U + drop, 5)) };
  }
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p);
    const float ls = frzSmooth(0.0f, 1.0f, S.s * 1.5f - (1.0f - p.y) * 0.5f);   // the top turns first
    T3C xm = F2_PINE;
    const float hb = t3Hash(p.i * 7331U + 5U);
    if (hb < bulbs) {                                                    // bulbs: 1 in 6 Color 3 (white), the rest split between Color 1 and 2
      const float hc = t3Hash(p.i * 3119U + 1U);
      xm = t3Mul(f2Xmas(hc < 1.0f / 6.0f ? 2 : (hc < 7.0f / 12.0f ? 0 : 1)), 0.8f + 0.2f * sin_t(T * 0.9f + hb * 40.0f));
    }
    const float snowTw = frzTw(p, T, 1.5f) * (cap ? 0.25f + 0.75f * frzSmooth(0.45f, 0.9f, p.y) : 0.5f);
    xm = t3Lerp(xm, T3_WHITE, snowTw);
    T3C c = t3Lerp(f2Foliage(p, T, 0.32f), xm, ls);
    for (int k = 0; k < nP; k++) {
      const float dx = p.x - pt[k].x, dy = (p.y - pt[k].y) * 1.6f, dz = p.z - pt[k].z, dd = dx * dx + dy * dy + dz * dz;
      if (dd < pt[k].r2) { c = t3Lerp(c, pt[k].c, 1.0f - sqrtf(dd / pt[k].r2)); break; }
    }
    t3Set(i, c);
  }
}
static const char _data_FX_MODE_F2X_LEAF_TO_SNOW[] PROGMEM = "Fall2Xmas Leaf to Snow@!,Leaves,Season len,Bulbs,Sway,Snow cap;Bulb 1,Bulb 2,White bulbs;!;1;o1=1,pal=0,k0=C80A0A,k1=0A8C1E,k2=FFA040";

// Christmas bulb color for a pixel: share ws is Color 3 (white), the rest split evenly between Color 1 and Color 2
static inline T3C f2Bulb(uint16_t i, float ws) {
  const float h = t3Hash(i * 5557U + 9U);
  return f2Xmas(h < ws ? 2 : (t3Hash(i * 3119U + 1U) < 0.5f ? 0 : 1));
}

// --- Fall2Xmas Harvest to Holly: evergreen with red holly berries climbs the tree on a ragged, sparking front, then sparkles out back to fall ---
void mode_f2x_harvest_holly(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  T *= F2_TS;
  const F2S S = f2Season(T);
  const float berries = 0.86f - SEGMENT.intensity / 255.0f * 0.22f;     // Intensity: more holly berries
  const float rough = SEGMENT.custom2 / 255.0f * 0.25f;                  // Custom 2: how ragged the climbing front is
  const float twk = SEGMENT.custom3 / 31.0f;                             // Custom 3: white twinkle
  const bool edge = SEGMENT.check1;                                      // Check 1: gold sparks along the front
  const T3C berry = t3C(SEGCOLOR(0)), holly = t3C(SEGCOLOR(1)), white = t3C(SEGCOLOR(2));
  const float h = -0.15f - rough * 0.5f + S.s * (1.3f + rough);          // front height
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p);
    const float nx = p.x * FRZ_INV_R, nz = p.z * FRZ_INV_R;
    const T3C fall = f2Foliage(p, T, 0.4f);
    // holly: leafy greens with clusters of red berries and a few white twinkles
    const float leaf = frzNoise(nx * 4.0f, p.y * 7.0f, nz * 4.0f);
    T3C xm = t3Mul(holly, 0.35f + 0.45f * leaf);
    if (frzNoise(nx * 7.0f + 20.0f, p.y * 11.0f, nz * 7.0f) > berries) xm = t3Mul(berry, 0.85f + 0.15f * sin_t(T * 1.3f + p.i));
    xm = t3Lerp(xm, white, frzTw(p, T, 1.6f) * twk);
    T3C c;
    if (S.back) {                                                         // sparkle out back to fall
      const float q = (1.0f - S.s) * 1.08f, th = t3Hash(p.i * 5381U + S.cyc * 31U);
      c = q < th ? xm : (q - th < 0.08f ? t3Lerp(fall, T3_WHITE, 1.0f - (q - th) / 0.08f) : fall);
    } else {
      const float g = h + rough * (frzNoise(nx * 3.0f, p.y * 2.0f + T * 0.3f, nz * 3.0f) - 0.5f) * 2.0f - p.y;   // > 0 below the front
      c = g > 0.0f ? xm : fall;
      if (edge && fabsf(g) < 0.035f && S.s > 0.0f && S.s < 1.0f) c = t3Lerp(c, F2_GOLD, (1.0f - fabsf(g) / 0.035f) * (t3Sparkle(p, T, 0.5f) ? 1.0f : 0.5f));
    }
    t3Set(i, c);
  }
}
static const char _data_FX_MODE_F2X_HARVEST_HOLLY[] PROGMEM = "Fall2Xmas Harvest to Holly@!,Berries,Season len,Front rough,Twnk,Edge sparks;Berries,Holly,Twnk;!;1;c3=12,o1=1,pal=0,k0=C80A0A,k1=0A8C1E,k2=FFA040";

// --- Fall2Xmas Wind Sweep: a gust sweeps once around the tree, flipping fall to Christmas bulbs as it passes, then sweeps them back ---
void mode_f2x_wind_sweep(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  T *= F2_TS;
  const F2S S = f2Season(T);
  const float ws = SEGMENT.intensity / 255.0f;                           // Intensity: white bulbs (default 1 in 6)
  const float lean = (SEGMENT.custom2 / 255.0f - 0.5f) * 2.0f * T3_TAU;  // Custom 2: how much the sweep leans (twists up the tree)
  const float glit = SEGMENT.custom3 / 31.0f;                            // Custom 3: glitter on the bulbs
  const float dir = SEGMENT.check1 ? -1.0f : 1.0f;                       // Check 1: sweep the other way around
  const float a0 = t3HashS(S.cyc, 9) * T3_TAU;                           // each loop starts from a new side
  const float done = (S.back ? 1.0f - S.s : S.s) * (T3_TAU + 0.6f);      // how far round the gust has gone
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p);
    const T3C fall = f2Foliage(p, T, 0.4f);
    T3C xm = t3Mul(f2Bulb(p.i, ws), 0.85f + 0.15f * sin_t(T * 0.9f + t3Hash(p.i * 7331U + 5U) * 40.0f));
    if (t3Hash(p.i * 4049U + 11U) < glit * 0.5f) xm = t3Lerp(xm, T3_WHITE, frzTw(p, T, 2.0f));
    const float rel = t3Frac((dir * (p.a - a0) - p.y * lean) / T3_TAU) * T3_TAU + 0.3f * t3Hash(p.i * 613U + S.cyc);
    const float gap = done - rel;                                         // > 0 once the gust has passed this pixel
    const T3C from = S.back ? xm : fall, to = S.back ? fall : xm;
    T3C c = gap > 0.0f ? to : from;
    if (gap > 0.0f && gap < 0.35f) c = t3Lerp(c, T3_WHITE, (1.0f - gap / 0.35f) * (t3Sparkle(p, T, 0.6f) ? 1.0f : 0.35f));   // sparkle on the gust
    else if (gap <= 0.0f && gap > -0.25f) c = t3Lerp(c, F2_GOLD, 0.5f * (1.0f + gap / 0.25f));   // leaves stir just ahead of it
    t3Set(i, c);
  }
}
static const char _data_FX_MODE_F2X_WIND_SWEEP[] PROGMEM = "Fall2Xmas Wind Sweep@!,White bulbs,Season len,Lean,Glit,Rev;Bulb 1,Bulb 2,White bulbs;!;1;ix=43,c2=160,c3=10,pal=0,k0=C80A0A,k1=0A8C1E,k2=FFA040";

// --- Fall2Xmas Lights Pop On: Christmas bulbs pop on one at a time all over the fall tree until it's fully lit, then pop off back to fall ---
void mode_f2x_lights_pop(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  T *= F2_TS;
  const F2S S = f2Season(T);
  const float ws = SEGMENT.intensity / 255.0f;                           // Intensity: white bulbs (default 1 in 6)
  const float flash = SEGMENT.custom2 / 255.0f;                          // Custom 2: white pop flash
  const float glit = SEGMENT.custom3 / 31.0f;                            // Custom 3: glitter once lit
  const bool clusters = SEGMENT.check1;                                  // Check 1: neighbors pop on together
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p);
    const T3C fall = t3Lerp(f2Foliage(p, T, 0.4f), F2_GOLD, frzTw(p, T, 1.2f) * 0.5f);
    T3C xm = t3Mul(f2Bulb(p.i, ws), 0.85f + 0.15f * sin_t(T * 0.9f + t3Hash(p.i * 7331U + 5U) * 40.0f));
    if (t3Hash(p.i * 4049U + 11U) < glit * 0.5f) xm = t3Lerp(xm, T3_WHITE, frzTw(p, T, 2.0f));
    float th = t3Hash(p.i * 5381U + S.cyc * 31U);                         // when this bulb pops
    if (clusters) th = t3Clamp(0.7f * frzSmooth(0.2f, 0.8f, frzNoise(p.x * FRZ_INV_R * 3.0f + S.cyc * 5.0f, p.y * 5.0f, p.z * FRZ_INV_R * 3.0f)) + 0.3f * th);
    const float q = (S.back ? 1.0f - S.s : S.s) * 1.08f, k = q - th;
    const T3C from = S.back ? xm : fall, to = S.back ? fall : xm;
    T3C c = k < 0.0f ? from : to;
    if (k >= 0.0f && k < 0.05f) c = t3Lerp(c, T3_WHITE, (1.0f - k / 0.05f) * (S.back ? 1.0f : flash));
    t3Set(i, c);
  }
}
static const char _data_FX_MODE_F2X_LIGHTS_POP[] PROGMEM = "Fall2Xmas Lights Pop On@!,White bulbs,Season len,Pop flash,Glit,In clusters;Bulb 1,Bulb 2,White bulbs;!;1;ix=43,c2=170,c3=10,pal=0,k0=C80A0A,k1=0A8C1E,k2=FFA040";

// --- Fall2Xmas Cider to Candy Cane: warm cider spirals turn into a crisp candy cane spiral, poured from the top ---
// The stripes keep the same slant all the way up: where the tree is narrow they wrap around faster,
// using g(y) = integral of 1 / radius, so the angle on the real tree matches the Stripe angle slider.
static float f2G[65];                                                     // g(y) at y = 0, 1/64 .. 1
static bool f2GReady = false;
static float f2Wrap(float y) {
  if (!f2GReady) {
    f2G[0] = 0.0f;
    for (int k = 1; k <= 64; k++) f2G[k] = f2G[k - 1] + (1.0f / 64.0f) / t3ConeR((k - 0.5f) / 64.0f);
    f2GReady = true;
  }
  const float f = t3Clamp(y) * 64.0f; const int k = f >= 64.0f ? 63 : (int)f;
  return f2G[k] + (f2G[k + 1] - f2G[k]) * (f - k);
}
void mode_f2x_cider_candy(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  T *= F2_TS;
  const F2S S = f2Season(T);
  const float nS = (float)(8 - (SEGMENT.intensity * 6) / 255);           // Intensity: stripe thickness (thin = 8 red/white pairs around, thick = 2)
  const float ang = (15.0f + SEGMENT.custom2 / 255.0f * 60.0f) * (3.14159265f / 180.0f);   // Custom 2: stripe angle, 15..75 degrees from level
  const float slope = cos_t(ang) / sin_t(ang);                           // 1 / tan(angle)
  const float spark = SEGMENT.custom3 / 31.0f;                           // Custom 3: sparkle
  const bool pin = SEGMENT.check1;                                       // Check 1: thin Color 3 pinstripe
  const T3C red = t3C(SEGCOLOR(0)), wht = t3C(SEGCOLOR(1)), acc = t3C(SEGCOLOR(2));
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p);
    const float u = t3Frac((p.a + f2Wrap(p.y) * slope) / T3_TAU * nS - T * 0.15f);   // the stripes climb as they turn
    const float ls = frzSmooth(0.0f, 1.0f, (S.s * 1.4f - (1.0f - p.y) * 0.4f) * 2.5f);   // short pour edge
    const float soft = 0.5f + 0.5f * sin_t(u * T3_TAU);                  // fall: soft cider swirl
    T3C fall = t3Lerp(t3Mul(f2Fall(u * 0.5f + p.y * 0.2f + T * 0.02f), 0.55f), T3C{ 255, 205, 140 }, soft * soft * 0.35f);
    // crisp stripes: hard edges, no blending between red and white
    const T3C xm = (pin && u > 0.42f && u < 0.47f) ? acc : (u < 0.5f ? red : wht);
    T3C c = t3Lerp(fall, xm, ls);
    if (t3Hash(p.i * 4049U + 11U) < spark * 0.5f) c = t3Lerp(c, t3Lerp(F2_GOLD, T3_WHITE, ls), frzTw(p, T, 2.5f) * (1.0f - 0.6f * ls));   // lighter over the stripes so they stay crisp
    t3Set(i, c);
  }
}
static const char _data_FX_MODE_F2X_CIDER_CANDY[] PROGMEM = "Fall2Xmas Cider to Candy Cane@!,Thick,Season len,Stripe angle,Sprk,Pinstripe;Stripe 1,Stripe 2,Pinstripe;!;1;ix=220,c3=14,o1=1,pal=0,k0=E00A14,k1=FFFFFF,k2=0A8C1E";

// --- Fall2Xmas Tree Lighting: a spark spirals up from the base lighting each bulb, the star bursts on top, then the bulbs sparkle out back to fall ---
// Bulbs: Intensity sets the share that are Color 3 (white); the rest are split evenly between Color 1 and Color 2.
void mode_f2x_tree_lighting(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  T *= F2_TS;
  const F2S S = f2Season(T);
  const float whiteShare = SEGMENT.intensity / 255.0f;                   // Intensity: white bulbs (default 1 in 5)
  const float turns = 2.0f + SEGMENT.custom2 / 255.0f * 6.0f;            // Custom 2: turns of the spark around the tree
  const float glit = SEGMENT.custom3 / 31.0f;                            // Custom 3: glitter once lit
  const bool sparks = SEGMENT.check1;                                    // Check 1: sparks trail behind the spark
  const float s = S.back ? 1.0f : S.s;
  const float f = -0.12f + t3Clamp(s / 0.85f) * 1.26f;                   // spark height along the spiral
  const float burst = s > 0.85f ? 1.0f - (s - 0.85f) / 0.15f : 0.0f;
  const float dim = 1.0f - 0.9f * frzSmooth(0.0f, 0.1f, s);              // the unlit tree fades down as the spark starts
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p);
    const T3C fall = f2Foliage(p, T, 0.4f * (0.8f + 0.2f * sin_t(T * 0.8f)));
    const float hb = t3Hash(p.i * 7331U + 5U);
    T3C bulb = hb < whiteShare ? f2Xmas(2) : f2Xmas(t3Hash(p.i * 3119U + 1U) < 0.5f ? 0 : 1);
    bulb = t3Mul(bulb, 0.85f + 0.15f * sin_t(T * 0.9f + hb * 40.0f));
    if (t3Hash(p.i * 4049U + 11U) < glit * 0.5f) bulb = t3Lerp(bulb, T3_WHITE, frzTw(p, T, 2.0f));
    if (p.y > 0.93f) bulb = F2_STAR;                                      // star on top
    T3C c;
    if (S.back) {
      const float q = (1.0f - S.s) * 1.08f, th = t3Hash(p.i * 5381U + S.cyc * 31U);   // sparkle out: each bulb flips at its own moment
      if (q < th) c = bulb;
      else if (q - th < 0.08f) c = t3Lerp(fall, T3_WHITE, 1.0f - (q - th) / 0.08f);  // white sparkle as it goes
      else c = fall;
    } else {
      const float d = frzAngDiff(p.a, turns * T3_TAU * p.y);
      const float tp = p.y + d / (turns * T3_TAU);                       // when the spark passes this pixel
      const float gap = f - tp;
      if (gap > 0.0f) c = gap < 0.03f ? t3Lerp(bulb, T3_WHITE, 1.0f - gap / 0.03f) : bulb;
      else c = t3Mul(fall, dim);
      if (s > 0.0f && fabsf(gap) < 0.012f) c = t3Lerp(c, T3C{ 255, 200, 90 }, 1.0f - fabsf(gap) / 0.012f);
      else if (sparks && gap > 0.0f && gap < 0.06f && t3Sparkle(p, T, 0.25f)) c = t3Lerp(c, F2_STAR, 0.8f);
      if (burst > 0.0f) c = t3Lerp(c, F2_STAR, burst * burst * (0.3f + 0.7f * p.y));
    }
    t3Set(i, c);
  }
}
static const char _data_FX_MODE_F2X_TREE_LIGHTING[] PROGMEM = "Fall2Xmas Tree Lighting@!,White bulbs,Season len,Spiral turns,Glit,Trail sparks;Bulb 1,Bulb 2,White bulbs;!;1;ix=51,c2=90,c3=10,o1=1,pal=0,k0=C80A0A,k1=0A8C1E,k2=FFA040";
// AI: below section was generated by an AI
// --- 3D Raindrop Ripples: drops land on random spots of the tree and send rings rolling out through the 3D map ---
// Rings are spheres growing from the impact point, so where they cut the tree they show up as rolling circles;
// rings from different drops pass through each other and add up where they cross.
#define RD_MAX 16
struct RdDrop { float x, y, z, t0; uint8_t col; };
struct RdState { T3State st; float next; uint8_t n; RdDrop d[RD_MAX]; };
void mode_3d_raindrop_ripples(void) {
  if (!SEGENV.allocateData(sizeof(RdState))) { mode_static(); return; }
  float T; if (!t3Time(T)) { mode_static(); return; }
  RdState* s = reinterpret_cast<RdState*>(SEGENV.data);
  const uint16_t len = SEGLEN;
  if (SEGENV.call == 0 || s->next - T > 10.0f) { s->n = 0; s->next = T; }     // start, or the effect clock wrapped
  const float life = 0.8f + SEGMENT.custom3 / 31.0f * 2.6f;                    // Ring reach: seconds a ring keeps growing
  const float vel = 0.2f;                                                       // ring growth, tree heights per second
  if (T >= s->next) {                                                           // Intensity: drops per second
    const float rate = 0.6f + SEGMENT.intensity / 255.0f * 7.4f;
    s->next = T + (0.4f + 1.2f * hw_random8() / 255.0f) / rate;
    if (s->n < RD_MAX) { T3P q; t3Point(hw_random16(len), q); s->d[s->n++] = { q.x, q.y, q.z, T, hw_random8() }; }
  }
  for (int k = 0; k < s->n; ) {                                                 // retire finished rings
    const float age = T - s->d[k].t0;
    if (age < 0.0f || age > life) { s->d[k] = s->d[--s->n]; continue; }
    k++;
  }
  const float w = 0.012f + SEGMENT.custom1 / 255.0f * 0.04f;                    // Ring width
  const float bg = SEGMENT.custom2 / 255.0f;                                    // Background glow
  const T3C base = t3Mul(wvPal(T * 0.02f), 0.01f + 0.2f * bg);
  T3C col[RD_MAX];
  for (int k = 0; k < s->n; k++) col[k] = wvPal(s->d[k].col / 255.0f);
  T3P p;
  for (int i = 0; i < len; i++) {
    t3Point(i, p);
    T3C c = base;
    for (int k = 0; k < s->n; k++) {
      const RdDrop& d = s->d[k];
      const float dx = p.x - d.x, dy = p.y - d.y, dz = p.z - d.z;
      const float dd = sqrtf(dx * dx + dy * dy + dz * dz), age = T - d.t0;
      const float x = (dd - age * vel) / w;
      if (x > -3.0f && x < 3.0f) {
        const float k2 = expf(-x * x) * (1.0f - age / life);
        c = t3Add(c, t3Mul(col[k], k2));
        if (SEGMENT.check2 && k2 > 0.55f && t3Sparkle(p, T, 0.3f)) c = t3Lerp(c, T3_WHITE, 0.6f);   // Sparkly crests
      }
      if (SEGMENT.check1 && age < 0.15f && dd < 0.035f) c = t3Lerp(c, T3_WHITE, 1.0f - age / 0.15f);  // Splash flash
    }
    t3Set(i, c);
  }
}
static const char _data_FX_MODE_3D_RAINDROP_RIPPLES[] PROGMEM = "3D Raindrop Ripples@!,Drop rate,Ring wd,Bg glow,Ring reach,Splash flash,Sparkly crests;C1,C2,C3;!;1;sx=100,ix=110,c1=40,c2=60,o1=1,pal=0,k0=28C8FF,k1=785AFF,k2=1EFFBE";

// --- 3D Light Sculpture: a hollow glowing shape inside the tree spins on two axes and morphs diamond -> sphere -> cube ---
// The shape is the surface of a p-norm ball: p = 1 is a diamond (octahedron), p = 2 a sphere, large p a cube.
// A pixel lights only where the shell passes through it, so the shape is drawn by the tree's own depth.
static inline float lsNorm(float x, float y, float z, float pw) {
  x = fabsf(x); y = fabsf(y); z = fabsf(z);
  const float m = fmaxf(x, fmaxf(y, z)) + 1e-6f;                   // scale by the largest part to keep powf in range
  return m * powf(powf(x / m, pw) + powf(y / m, pw) + powf(z / m, pw), 1.0f / pw);
}
static inline float lsPow(float m) { return m < 0.5f ? 1.0f + m * 2.0f : 2.0f + (m - 0.5f) * 20.0f; }   // 0 diamond, .5 sphere, 1 cube
static inline T3C lsColor(float m) {
  if (SEGMENT.palette != 0) return t3Pal(m * 0.999f);
  const T3C c0 = t3C(SEGCOLOR(0)), c1 = t3C(SEGCOLOR(1)), c2 = t3C(SEGCOLOR(2));
  return m < 0.5f ? t3Lerp(c0, c1, m * 2.0f) : t3Lerp(c1, c2, (m - 0.5f) * 2.0f);
}
// how strongly pixel p lies on a shell of size sz and thickness th, rotated by (a around y, b around x)
static inline float lsShell(const T3P& p, float cy, float a, float b, float pw, float sz, float th) {
  const float x = p.x, y = p.y - cy, z = p.z;
  if (fabsf(x) > sz + th || fabsf(y) > sz + th + 0.05f || fabsf(z) > sz + th) {
    const float r = sqrtf(x * x + y * y + z * z);                  // quick reject: outside the bounding sphere of any shape
    if (r > (sz + th) * 1.74f) return 0.0f;
  }
  const float ca = cos_approx(a), sa = sin_approx(a), cb = cos_approx(b), sb = sin_approx(b);
  const float x1 = x * ca - z * sa, z1 = x * sa + z * ca;
  const float y1 = y * cb - z1 * sb, z2 = y * sb + z1 * cb;
  if (fabsf(x1) + fabsf(y1) + fabsf(z2) < sz - th) return 0.0f;   // deep inside even the diamond
  const float d = fabsf(lsNorm(x1, y1, z2, pw) - sz);
  return d < th ? 1.0f - d / th : 0.0f;
}
void mode_3d_light_sculpture(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  // Hold shape: the Morph slider picks the shape instead of setting how fast it morphs
  const float m = SEGMENT.check1 ? SEGMENT.custom2 / 255.0f
                                 : 0.5f + 0.5f * sin_t(T * (0.05f + SEGMENT.custom2 / 255.0f * 0.45f));
  const float pw = lsPow(m);
  const float sz = (0.10f + SEGMENT.intensity / 255.0f * 0.12f) * (1.0f + 0.12f * sin_t(T * 0.9f));   // Size, gently breathing
  const float th = 0.015f + SEGMENT.custom1 / 255.0f * 0.04f;                                         // Shell thickness
  const float a = T * 0.6f, b = T * 0.37f, cy = 0.36f;
  const T3C col = lsColor(m), col2 = lsColor(1.0f - m);
  const T3C base = t3Mul(col, SEGMENT.custom3 / 31.0f * 0.12f);                                       // Background glow
  const bool two = SEGMENT.check2, sparkle = SEGMENT.check3;
  const float pw2 = lsPow(1.0f - m);
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p);
    T3C c = base;
    float k = lsShell(p, cy, a, b, pw, sz, th);
    if (k > 0.0f) c = t3Lerp(t3Mul(col, k), T3_WHITE, k * k * 0.5f);
    if (two) {                                                     // Second shape: smaller, counter-rotating, opposite morph
      const float k2 = lsShell(p, cy, -a * 1.3f, b * 0.8f + 1.0f, pw2, sz * 0.55f, th * 0.8f);
      if (k2 > k) c = t3Lerp(t3Mul(col2, k2), T3_WHITE, k2 * k2 * 0.5f);
      k = fmaxf(k, k2);
    }
    if (sparkle && k > 0.3f && t3Sparkle(p, T, 0.12f)) c = T3_WHITE;  // Edge sparkle
    t3Set(i, c);
  }
}
static const char _data_FX_MODE_3D_LIGHT_SCULPTURE[] PROGMEM = "3D Light Sculpture@!,Size,Shell thick,Morph spd,Bg glow,Hold shape,Second shape,Edge sprk;Diamond,Sphere,Cube;!;1;sx=100,c1=100,c2=100,c3=3,pal=0,k0=FF3CC8,k1=508CFF,k2=3CFFC8";
// AI: end
// AI: below section was generated by an AI
// --- 3D Christmas Ugly Sweater: the tree becomes a hand-knit sweater of Fair Isle bands ---
// Each band is a small repeating motif (X = stitch in the band's pattern color). Rows are stacked by real
// height; around the tree every row holds a whole number of motif repeats, so the pattern meets itself with
// no seam. Neighboring bands turn in opposite directions.
struct SwBand { const char* const* rows; uint8_t n, w, bg, fg; };   // bg / fg: 0 = Color 1, 1 = Color 2, 2 = Color 3
static const char* const SW_ZIG[]   = { "X...", ".X.X", "..X." };
static const char* const SW_PLAIN[] = { "...." };
static const char* const SW_FLAKE[] = { "...X.....", ".X.X.X...", "..XXX....", "XXX.XXX..", "..XXX....", ".X.X.X...", "...X....." };
static const char* const SW_DOTS[]  = { ".X." };
static const char* const SW_TREE[]  = { "...X....", "..XXX...", ".XXXXX..", "XXXXXXX.", "...X...." };
static const char* const SW_HEART[] = { ".X...X..", "XXX.XXX.", "XXXXXXX.", ".XXXXX..", "..XXX...", "...X...." };
static const SwBand SW_BANDS[] = {               // listed top band first
  { SW_ZIG, 3, 4, 0, 1 }, { SW_PLAIN, 1, 4, 1, 1 }, { SW_FLAKE, 7, 9, 2, 1 }, { SW_DOTS, 1, 3, 0, 1 },
  { SW_TREE, 5, 8, 1, 2 }, { SW_ZIG, 3, 4, 2, 1 }, { SW_HEART, 6, 8, 1, 0 }, { SW_DOTS, 1, 3, 2, 1 },
};
static constexpr int SW_NB = sizeof(SW_BANDS) / sizeof(SW_BANDS[0]);
void mode_3d_xmas_sweater(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  static uint8_t rowBand[64], rowLine[64]; static int rowsTotal = 0;
  if (!rowsTotal) for (int b = 0; b < SW_NB; b++) for (int j = 0; j < SW_BANDS[b].n && rowsTotal < 64; j++) { rowBand[rowsTotal] = b; rowLine[rowsTotal] = j; rowsTotal++; }
  const float scale = 0.6f + SEGMENT.intensity / 255.0f * 0.8f;           // Stitch size
  const float cw = 0.042f * scale, ch = 0.03f * scale;
  const float texture = SEGMENT.custom1 / 255.0f * 0.35f;                 // Knit texture
  const bool sameWay = SEGMENT.check1, glitter = SEGMENT.check2;
  const T3C col[3] = { t3C(SEGCOLOR(0)), t3C(SEGCOLOR(1)), t3C(SEGCOLOR(2)) };
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p);
    const int row = (int)floorf(p.y / ch);
    const int r = ((rowsTotal - 1 - row) % rowsTotal + rowsTotal) % rowsTotal;
    const SwBand& b = SW_BANDS[rowBand[r]];
    const char* line = b.rows[b.n - 1 - rowLine[r]];
    const float hc = (row + 0.5f) * ch;                                   // whole repeats around this row
    int cols = (int)(T3_TAU * t3ConeR(hc < 0.0f ? 0.0f : (hc > 1.0f ? 1.0f : hc)) / cw / b.w + 0.5f) * b.w;
    if (cols < b.w) cols = b.w;
    const float dir = (sameWay || (rowBand[r] & 1)) ? 1.0f : -1.0f;
    const float u = t3Frac((p.a + dir * T * 0.12f) / T3_TAU);
    const int c = (int)(u * cols) % b.w;
    T3C px = col[line[c] == 'X' ? b.fg : b.bg];
    px = t3Mul(px, 1.0f - texture + texture * t3Hash(p.i * 3U + 1U));
    if (glitter && line[c] == 'X' && t3Sparkle(p, T, 0.05f)) px = T3_WHITE;
    t3Set(i, px);
  }
}
static const char _data_FX_MODE_3D_XMAS_SWEATER[] PROGMEM = "3D Christmas Ugly Sweater@!,Stitch size,Knit texture,,,Same dir,Glit;Red,White,Green;;1;sx=60,c1=100,k0=C8102E,k1=FFF0E1,k2=0B782D";

// --- 3D Christmas Mirror Ornament: seen from the street the tree is a giant mirrored glass ball ---
// Each pixel gets a surface normal from the real tree shape; the view ray from the street is reflected off it
// and looks up a cozy room: firelight on one side, a moonlit window on the other, a ring of colored lights
// and a bright highlight. The room slowly turns, so the reflections slide across the tree.
static const T3C MO_C9[5] = { { 255, 20, 10 }, { 0, 200, 40 }, { 30, 80, 255 }, { 255, 140, 0 }, { 255, 255, 255 } };
void mode_3d_xmas_mirror(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  const float rot = T * 0.25f, cr = cos_t(rot), sr = sin_t(rot);
  const float fire = 0.4f + SEGMENT.custom1 / 255.0f * 0.6f, win = 0.4f + SEGMENT.custom2 / 255.0f * 0.6f;
  const int nLights = 8 + SEGMENT.custom3;                                // String lights in the reflection
  const float hiPow = 10.0f + SEGMENT.intensity / 255.0f * 70.0f;          // Highlight sharpness
  const bool ring = SEGMENT.check1, usePal = SEGMENT.palette != 0;
  const T3C fireC = t3C(SEGCOLOR(0)), winC = t3C(SEGCOLOR(1)), hiC = t3C(t3Or(SEGCOLOR(2), WHITE));
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p);
    const float r = sqrtf(p.x * p.x + p.z * p.z) + 1e-3f;
    float nx = p.x / r, ny = 0.45f, nz = p.z / r;
    const float L = sqrtf(nx * nx + ny * ny + nz * nz); nx /= L; ny /= L; nz /= L;
    const float dn = -nz;                                                 // view ray (0,0,-1) from the street
    const float Rx = -2.0f * dn * nx, Ry = -2.0f * dn * ny, Rz = -1.0f - 2.0f * dn * nz;
    const float x = Rx * cr - Rz * sr, z = Rx * sr + Rz * cr, y = Ry;
    T3C c = t3Lerp({ 20, 6, 2 }, { 3, 4, 14 }, fminf(1.0f, fmaxf(0.0f, y * 1.5f + 0.5f)));
    c = t3Lerp(c, fireC, fire * 0.95f * expf(-((x + 0.85f) * (x + 0.85f) + (y + 0.1f) * (y + 0.1f) + z * z) * 5.0f));
    c = t3Lerp(c, winC, win * 0.9f * expf(-((x - 0.8f) * (x - 0.8f) + (y - 0.35f) * (y - 0.35f) + (z - 0.2f) * (z - 0.2f)) * 6.0f));
    if (ring && fabsf(y - 0.05f) < 0.08f) {
      const float az = atan2f(z, x), step = T3_TAU / nLights;
      const int k = (int)floorf(az / step + 0.5f);
      if (fabsf(az - k * step) < 0.06f) {
        const int kk = ((k % nLights) + nLights) % nLights;
        c = t3Lerp(c, usePal ? t3Pal((float)kk / nLights) : MO_C9[kk % 5], 0.9f);
      }
    }
    const float sp = fmaxf(0.0f, x * 0.6f + y * 0.7f - z * 0.39f);
    c = t3Lerp(c, hiC, powf(sp, hiPow));
    t3Set(i, c);
  }
}
static const char _data_FX_MODE_3D_XMAS_MIRROR[] PROGMEM = "3D Christmas Mirror Ornament@!,Hilite sharp,Firelight,Window light,String lts,Colored lts;Firelight,Window,Hilite;!;1;sx=80,ix=110,c1=200,c2=200,o1=1,pal=0,k0=FF6E1E,k1=96BEFF,k2=FFFFFF";
// AI: end
// AI: below section was generated by an AI
// Christmas round two: whole-tree effects where every pixel is lit with bold color or texture
static const T3C XQ_CREAM = { 255, 240, 225 }, XQ_NAVY = { 10, 20, 80 };

// --- 3D Christmas Patchwork Quilt: squares of Christmas fabrics with stitching; now and then a square flips to new fabric ---
void mode_3d_xmas_quilt(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  T3C red, green, gold; t3XmasColors(red, green, gold);
  const T3C pal4[4] = { red, green, gold, XQ_CREAM };
  static const uint8_t FAB[6][2] = { { 0, 3 }, { 1, 3 }, { 0, 1 }, { 2, 0 }, { 3, 1 }, { 1, 2 } };
  const float scale = 0.7f + SEGMENT.intensity / 255.0f * 0.8f;           // Patch size
  const float cw = 0.13f * scale, ch = 0.12f * scale;
  const float period = 20.0f - SEGMENT.custom2 / 255.0f * 16.0f;          // Flips: seconds between flips of one patch
  const float stitch = SEGMENT.custom1 / 255.0f;                          // Stitching brightness
  const bool usePal = SEGMENT.palette != 0, glitter = SEGMENT.check1;
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p);
    const int row = (int)floorf(fmaxf(p.y, 0.0f) / ch);
    const float hc = fminf(1.0f, (row + 0.5f) * ch);
    int cols = (int)(T3_TAU * t3ConeR(hc) / cw + 0.5f); if (cols < 3) cols = 3;
    const float uu = t3Frac(p.a / T3_TAU) * cols;
    const int col = (int)uu % cols;
    const float u = uu - floorf(uu), v = p.y / ch - row;
    const uint32_t id = (uint32_t)row * 97U + (uint32_t)col;
    const float off = t3Hash(id * 7U) * period, ph = (T + off) / period;
    const uint32_t g = (uint32_t)floorf(ph);
    const float fr = ph - floorf(ph);
    T3C a, b;
    if (usePal) { a = t3Pal(t3Hash(id * 3U + g * 11U)); b = t3Pal(t3Hash(id * 19U + g * 23U)); }
    else { const int f = (int)(t3Hash(id * 13U + g * 31U) * 6.0f) % 6; a = pal4[FAB[f][0]]; b = pal4[FAB[f][1]]; }
    const int kind = (int)(t3Hash(id * 5U + g * 17U) * 4.0f) % 4;
    T3C c;
    if (kind == 0) c = t3Frac((u + v) * 2.5f) < 0.5f ? a : b;                                     // stripes
    else if (kind == 1) { const float du = t3Frac(u * 2.0f) - 0.5f, dv = t3Frac(v * 2.0f) - 0.5f; c = du * du + dv * dv < 0.07f ? b : a; }   // polka dots
    else if (kind == 2) c = t3Lerp(a, b, (((int)(u * 3.0f) + (int)(v * 3.0f)) & 1) * 0.5f + ((int)(u * 3.0f) & 1) * 0.25f);  // gingham
    else c = a;                                                                                     // solid
    if (u < 0.09f || v < 0.09f) c = t3Hash(p.i * 1U + 5U) < 0.6f ? t3Lerp(c, XQ_CREAM, stitch) : t3Mul(c, 0.3f);
    const float flip = fr > 0.94f ? fabsf(cos_t((fr - 0.94f) / 0.06f * 3.14159265f)) : 1.0f;
    c = t3Mul(c, 0.25f + 0.75f * flip);
    if (glitter && t3Sparkle(p, T, 0.02f)) c = T3_WHITE;
    t3Set(i, c);
  }
}
static const char _data_FX_MODE_3D_XMAS_QUILT[] PROGMEM = "3D Christmas Patchwork Quilt@!,Patch size,Stitching,Flips,,Glit;Red,Green,Gold;!;1;c1=200,pal=0,k0=C8102E,k1=0B782D,k2=FFAA28";

// --- 3D Christmas Gold Foil: crumpled foil; a light circles the tree so every wrinkle catches and loses it ---
void mode_3d_xmas_gold_foil(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  const float la = T * 0.4f, lx = cos_t(la), lz = sin_t(la), ly = 0.35f;
  const float k = 6.0f + SEGMENT.intensity / 255.0f * 10.0f;               // Crinkles: wrinkles per tree height
  const float depth = 0.8f + SEGMENT.custom2 / 255.0f * 2.8f;              // Crinkle depth
  const float pw = 3.0f + SEGMENT.custom1 / 255.0f * 17.0f;                // Shine: highlight sharpness
  const bool usePal = SEGMENT.palette != 0, glint = SEGMENT.check1;
  const T3C foil = usePal ? T3_WHITE : t3C(t3Or(SEGCOLOR(0), 0xE68C14));
  const T3C shade = t3C(t3Or(SEGCOLOR(1), 0x3C1900)), hi = t3C(t3Or(SEGCOLOR(2), 0xFFF0C8));
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p);
    const float r = sqrtf(p.x * p.x + p.z * p.z) + 1e-3f;
    const float n1 = frzNoise(p.x * k, p.y * k, p.z * k), n2 = frzNoise(p.x * k + 31.0f, p.y * k + 7.0f, p.z * k + 13.0f), n3 = frzNoise(p.x * k + 5.0f, p.y * k + 41.0f, p.z * k + 23.0f);
    float nx = p.x / r + (n1 - 0.5f) * depth, ny = 0.4f + (n2 - 0.5f) * depth, nz = p.z / r + (n3 - 0.5f) * depth;
    const float L = sqrtf(nx * nx + ny * ny + nz * nz) + 1e-6f;
    const float d = fmaxf(0.0f, (nx * lx + ny * ly + nz * lz) / L), spec = powf(d, pw);
    const T3C base = usePal ? t3Pal(n1 * 0.5f + p.y * 0.5f) : foil;
    T3C c = t3Lerp(shade, base, 0.25f + 0.75f * d);
    c = t3Lerp(c, hi, spec);
    if (glint && spec > 0.5f && t3Sparkle(p, T, 0.15f)) c = T3_WHITE;
    t3Set(i, c);
  }
}
static const char _data_FX_MODE_3D_XMAS_GOLD_FOIL[] PROGMEM = "3D Christmas Gold Foil@!,Crinkles,Shine,Crinkle depth,,Glints;Foil,Shadow,Hilite;!;1;sx=100,c1=80,pal=0,k0=E68C14,k1=3C1900,k2=FFF0C8";

// --- 3D Christmas Wrapping Paper: the tree is wrapped in turning Christmas prints; the paper tears away from the top to the next print ---
static T3C xwPrint(int m, const T3P& p, float T, float sc, const T3C& red, const T3C& green, const T3C& gold) {
  const float u = p.a * t3ConeR(p.y) / sc + T * 0.03f, v = p.y / sc;
  switch (((m % 4) + 4) % 4) {
    case 0: { const float st = t3Frac((u + v) * 9.0f); return st < 0.5f ? red : (st < 0.58f ? green : XQ_CREAM); }   // candy stripes
    case 1: {                                                                                                         // holly and berries
      const float cu = floorf(u / 0.09f), cv = floorf(v / 0.09f), fu = u / 0.09f - cu - 0.5f, fv = v / 0.09f - cv - 0.5f;
      const float h = t3Hash((uint32_t)(int)cu * 31U + (uint32_t)(int)cv * 7U + 1000U), rr = sqrtf(fu * fu + fv * fv);
      if (h < 0.45f && rr < 0.18f) return red;
      if (h > 0.85f && rr < 0.12f) return XQ_CREAM;
      return t3Lerp(green, { 0, 60, 20 }, t3Hash(p.i * 1U + 77U) * 0.5f);
    }
    case 2: {                                                                                                         // gold stars on navy
      const float cu = floorf(u / 0.08f), cv = floorf(v / 0.08f), fu = u / 0.08f - cu - 0.5f, fv = v / 0.08f - cv - 0.5f;
      const float star = 0.22f + 0.12f * cos_t(5.0f * atan2f(fv, fu));
      return (sqrtf(fu * fu + fv * fv) < star && (((int)cu + (int)cv) & 1) == 0) ? gold : XQ_NAVY;
    }
    default: { const float fu = t3Frac(u / 0.07f) - 0.5f, fv = t3Frac(v / 0.07f) - 0.5f; return fu * fu + fv * fv < 0.06f ? XQ_CREAM : red; }   // polka dots
  }
}
void mode_3d_xmas_wrapping_paper(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  T3C red, green, gold; t3XmasColors(red, green, gold);
  const float sc = 0.6f + SEGMENT.intensity / 255.0f * 0.8f;               // Print size
  const float per = 8.0f + SEGMENT.custom1 / 255.0f * 22.0f;               // Seconds per print
  const bool hold = SEGMENT.check1;                                         // Hold one print (chosen with Print)
  const int k = hold ? (SEGMENT.custom3 >> 3) : (int)floorf(T / per);
  const float ph = t3Frac(T / per);
  const float tear = (!hold && ph > 0.8f) ? 1.0f - (ph - 0.8f) / 0.2f * 1.1f : 2.0f;
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p);
    const float edge = tear + 0.04f * sin_t(p.a * 7.0f) + 0.03f * sin_t(p.a * 13.0f + k);
    T3C c = p.y > edge ? xwPrint(k + 1, p, T, sc, red, green, gold) : xwPrint(k, p, T, sc, red, green, gold);
    if (fabsf(p.y - edge) < 0.02f) c = { 255, 255, 240 };
    t3Set(i, c);
  }
}
static const char _data_FX_MODE_3D_XMAS_WRAPPING_PAPER[] PROGMEM = "3D Christmas Wrapping Paper@!,Print size,Sec/print,,Print,Hold print;Red,Green,Gold;;1;sx=100,c1=70,c3=0,k0=C8102E,k1=0B782D,k2=FFAA28";

// --- 3D Christmas Poinsettia: seen from the street a giant poinsettia blooms across the tree, slowly turning ---
void mode_3d_xmas_poinsettia(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  const T3C petal = t3C(t3Or(SEGCOLOR(0), 0xE60A1E)), leaf = t3C(t3Or(SEGCOLOR(1), 0x146E1E)), bud = t3C(t3Or(SEGCOLOR(2), 0xFFC81E));
  const float size = 0.7f + SEGMENT.intensity / 255.0f * 0.6f;             // Bloom size
  const float np = 5.0f + SEGMENT.custom1 / 255.0f * 7.0f;                 // Petals
  const float br = SEGMENT.custom2 / 255.0f * 0.16f;                        // Breathing
  const float rot = T * 0.08f, open = (1.0f - br) + br * sin_t(T * 0.5f);
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p);
    const float dx = p.x, dy = (p.y - 0.45f) * 0.62f, r = sqrtf(dx * dx + dy * dy) / size, a = atan2f(dy, dx);
    const float c1 = fabsf(cos_t(np * (a - rot) * 0.5f));
    const float R1 = 0.3f * open * powf(c1, 0.6f);
    const float R2 = 0.17f * open * powf(fabsf(cos_t(np * 0.75f * (a - rot - 0.4f) * 0.5f)), 0.6f);
    const float RL = 0.36f * powf(fabsf(cos_t(np * 0.625f * (a - rot - 0.3f) * 0.5f)), 0.6f);
    T3C c = { 0, 12, 4 };
    if (r < RL) c = t3Lerp(t3Mul(leaf, 0.35f), leaf, r / RL);
    if (r < R1) { c = t3Lerp(t3Mul(petal, 0.4f), petal, r / R1); if (c1 > 0.985f) c = t3Mul(c, 0.55f); }   // darker vein
    if (r < R2) c = t3Lerp(t3Lerp(petal, T3_WHITE, 0.15f), t3Mul(petal, 0.75f), r / R2);
    if (r < 0.035f) { c = t3Hash(p.i * 1U + 3U) < 0.5f ? bud : t3Mul(leaf, 1.3f); if (SEGMENT.check1 && t3Sparkle(p, T, 0.15f)) c = { 255, 255, 180 }; }
    t3Set(i, c);
  }
}
static const char _data_FX_MODE_3D_XMAS_POINSETTIA[] PROGMEM = "3D Christmas Poinsettia@!,Bloom size,Petals,Breath,,Glit center;Petals,Leaves,Center;;1;sx=90,c1=110,o1=1,k0=E60A1E,k1=146E1E,k2=FFC81E";

// --- 3D Christmas Velvet Swags: red velvet with a soft sheen, draped with shimmering gold ribbon swags ---
void mode_3d_xmas_velvet_swags(void) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  const T3C velvet = t3C(t3Or(SEGCOLOR(0), 0xBE1428)), gold = t3C(t3Or(SEGCOLOR(1), 0xFFB428)), knot = t3C(t3Or(SEGCOLOR(2), 0xFFC83C));
  const int rows = 2 + SEGMENT.intensity / 64;                             // Swag rows (2..5)
  const float per = 4.0f + SEGMENT.custom1 / 255.0f * 6.0f;                // Swags around
  const float sagD = 0.03f + SEGMENT.custom2 / 255.0f * 0.08f;             // Sag
  const bool glints = SEGMENT.check1;
  const float gap = 0.8f / rows;
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p);
    const float ca = fabsf(cos_t(p.a)), sheen = (1.0f - ca) * (1.0f - ca);
    T3C c = t3Lerp(t3Mul(velvet, 0.3f), velvet, 0.35f + 0.65f * sheen * (0.8f + 0.2f * frzNoise(p.x * 9.0f, p.y * 9.0f + T * 0.2f, p.z * 9.0f)));
    for (int k = 0; k < rows; k++) {
      const float top = 0.88f - k * gap;
      const float ang = p.a + T * 0.05f * ((k & 1) ? 1.0f : -1.0f) + k;
      const float seg = t3Frac(ang / (T3_TAU / per)), sag = sagD * sin_t(seg * 3.14159265f);
      const float d = fabsf(p.y - (top - sag));
      if (d < 0.022f) {
        const float g = 1.0f - d / 0.022f;
        c = t3Lerp(c, t3Lerp(t3Mul(gold, 0.8f), t3Lerp(gold, T3_WHITE, 0.5f), 0.5f + 0.5f * sin_t(ang * 12.0f - T * 3.0f)), g);
        if (glints && t3Sparkle(p, T * 1.5f, 0.08f)) c = { 255, 255, 230 };
      }
      if ((seg < 0.04f || seg > 0.96f) && fabsf(p.y - top) < 0.03f) c = knot;
    }
    t3Set(i, c);
  }
}
static const char _data_FX_MODE_3D_XMAS_VELVET_SWAGS[] PROGMEM = "3D Christmas Velvet Swags@!,Swag rows,Swags around,Sag,,Glints;Velvet,Ribbon,Knots;;1;sx=100,o1=1,k0=BE1428,k1=FFB428,k2=FFC83C";

// --- 3D Christmas Cardinals: a flock of red cardinals swirls around the snowy tree, lands on branches together, then lifts off ---
#define XC_MAX 30
struct XcBird { float x, y, z, vx, vy, vz; int16_t perch; };
struct XcState { T3State st; float lastT, clock; XcBird b[XC_MAX]; };
void mode_3d_xmas_cardinals(void) {
  if (!SEGENV.allocateData(sizeof(XcState))) { mode_static(); return; }
  float T; if (!t3Time(T)) { mode_static(); return; }
  XcState* s = reinterpret_cast<XcState*>(SEGENV.data);
  const int n = 8 + (SEGMENT.intensity * (XC_MAX - 8)) / 255;               // Birds
  if (SEGENV.call == 0) {
    s->lastT = T; s->clock = 0.0f;
    for (int k = 0; k < XC_MAX; k++) {
      const float h = 0.2f + hwRand() * 0.6f, a = hwRand() * T3_TAU, r = t3ConeR(h) * 1.2f;
      s->b[k] = { cos_t(a) * r, h, sin_t(a) * r, 0.0f, 0.0f, 0.0f, -1 };
    }
  }
  float dt = T - s->lastT; s->lastT = T;
  if (dt < 0.0f || dt > 0.1f) dt = 0.033f;
  s->clock += dt;
  const float landEvery = 12.0f + (255 - SEGMENT.custom2) / 255.0f * 24.0f; // Landing: how often the flock lands
  const float cyc = fmodf(s->clock, landEvery);
  const bool land = cyc > landEvery - 9.0f && cyc < landEvery - 3.0f;
  float cx = 0, cy = 0, cz = 0, ax = 0, ay = 0, az = 0;
  for (int k = 0; k < n; k++) { const XcBird& o = s->b[k]; cx += o.x; cy += o.y; cz += o.z; ax += o.vx; ay += o.vy; az += o.vz; }
  cx /= n; cy /= n; cz /= n; ax /= n; ay /= n; az /= n;
  T3P q;
  for (int k = 0; k < n; k++) {
    XcBird& b = s->b[k];
    if (land) {
      if (b.perch < 0) { const uint16_t j = hw_random16(SEGLEN); t3Point(j, q); const float rq = sqrtf(q.x * q.x + q.z * q.z); if (rq > 0.75f * t3ConeR(q.y)) b.perch = j; }
      if (b.perch >= 0) {
        t3Point(b.perch, q); const float f = fminf(1.0f, dt * 2.5f);
        b.x += (q.x - b.x) * f; b.y += (q.y - b.y) * f; b.z += (q.z - b.z) * f; b.vx = b.vy = b.vz = 0.0f;
        continue;
      }
    } else b.perch = -1;
    float sx = 0, sy = 0, sz = 0;
    for (int m = 0; m < n; m++) {
      if (m == k) continue;
      const XcBird& o = s->b[m];
      const float d = (o.x - b.x) * (o.x - b.x) + (o.y - b.y) * (o.y - b.y) + (o.z - b.z) * (o.z - b.z);
      if (d < 0.004f) { sx += b.x - o.x; sy += b.y - o.y; sz += b.z - o.z; }
    }
    const float r = sqrtf(b.x * b.x + b.z * b.z) + 1e-4f, tr = t3ConeR(t3Clamp(b.y)) * 1.25f, ang = atan2f(b.z, b.x);
    b.vx += ((cx - b.x) * 0.4f + (ax - b.vx) * 0.8f + sx * 6.0f + (tr - r) * (b.x / r) * 3.0f - sin_t(ang) * 0.5f) * dt;
    b.vz += ((cz - b.z) * 0.4f + (az - b.vz) * 0.8f + sz * 6.0f + (tr - r) * (b.z / r) * 3.0f + cos_t(ang) * 0.5f) * dt;
    b.vy += ((cy - b.y) * 0.3f + (ay - b.vy) * 0.8f + sy * 6.0f + (0.5f - b.y) * 0.6f + sin_t(T + ang) * 0.1f) * dt;
    const float v = sqrtf(b.vx * b.vx + b.vy * b.vy + b.vz * b.vz), mx = 0.35f;
    if (v > mx) { b.vx *= mx / v; b.vy *= mx / v; b.vz *= mx / v; }
    b.x += b.vx * dt; b.y += b.vy * dt; b.z += b.vz * dt;
  }
  const T3C bird = t3C(t3Or(SEGCOLOR(0), 0xE6000A)), tree = t3C(t3Or(SEGCOLOR(1), 0x060E0A)), snow = t3C(t3Or(SEGCOLOR(2), 0x3C4650));
  const float snowAmt = SEGMENT.custom1 / 255.0f;                            // Snow on the tree
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p);
    T3C c = t3Hash(p.i * 5U + 2U) < 0.25f * (0.3f + snowAmt) ? t3Lerp(tree, snow, 0.6f) : t3Lerp(tree, snow, 0.05f);
    for (int k = 0; k < n; k++) {
      const XcBird& b = s->b[k];
      const float d = (p.x - b.x) * (p.x - b.x) + (p.y - b.y) * (p.y - b.y) + (p.z - b.z) * (p.z - b.z);
      if (d < 0.0008f) {
        const bool twitch = b.perch >= 0 && sin_t(T * 9.0f + b.x * 50.0f) > 0.9f;
        c = t3Mul(twitch ? t3Lerp(bird, T3_WHITE, 0.35f) : bird, 1.0f - d / 0.0008f * 0.6f);
      }
    }
    t3Set(i, c);
  }
}
static const char _data_FX_MODE_3D_XMAS_CARDINALS[] PROGMEM = "3D Christmas Cardinals@!,Birds,Snow,Landing;Cardinal,Tree,Snow;;1;sx=100,ix=160,k0=E6000A,k1=060E0A,k2=3C4650";
// AI: below section was generated by an AI
/*
 * Light Show effects ("Show ..."): each effect is a little show with several sections.
 * Section slider (intensity): far left = Auto (plays every section in order with a crossfade),
 *   then one zone per section that locks the tree on that section.
 * Length slider (custom1): how long each section runs in Auto (5..40 s at default speed).
 * All sections use the tree's 3D pixel map (tree_map3d.h).
 */
static const T3C SH_W = { 255, 128, 33 }, SH_RED = { 255, 5, 3 }, SH_GRN = { 5, 217, 20 }, SH_GOLD = { 255, 140, 13 };
static const T3C SH_BLU = { 13, 51, 255 }, SH_WHT = { 255, 242, 230 }, SH_ORG = { 255, 64, 0 };
static const T3C SH_PNK = { 255, 51, 115 }, SH_PUR = { 140, 13, 255 }, SH_NIGHT = { 0, 5, 30 };
static const T3C SH_C9[5] = { SH_RED, SH_GRN, SH_BLU, SH_ORG, SH_GOLD };
static const T3C SH_CANDY[6] = { SH_PNK, { 77, 255, 51 }, { 255, 217, 0 }, { 51, 128, 255 }, SH_PUR, SH_ORG };

// colors/settings for the show being drawn (set by each mode before shRun)
static T3C shC0, shC1, shC2;
static bool shPal;
static float shGl;

static inline float shFr(float v) { return v - floorf(v); }
static inline float shG(float d, float w) { const float q = d / w, q2 = q * q; return q2 > 12.0f ? 0.0f : expf(-q2); }
static inline float shSS(float e0, float e1, float v) { const float t = t3Clamp((v - e0) / (e1 - e0)); return t * t * (3.0f - 2.0f * t); }
static inline float shAngD(float a, float b) { return (shFr((a - b) / T3_TAU + 0.5f) - 0.5f) * T3_TAU; }
static inline float shD3(const T3P& p, float x, float y, float z) { const float dx = p.x - x, dy = p.y - y, dz = p.z - z; return sqrtf(dx * dx + dy * dy + dz * dz); }
// soft twinkle (0..1) of pixel i: on for a share 'dens' of its cycles
static float shTw(uint32_t i, float T, float rate, float dens) {
  const float u = T * rate + t3Hash(i * 3U + 1U), c = floorf(u), f = u - c;
  if (t3HashS((uint32_t)c, i * 7U + 3U) >= dens) return 0.0f;
  const float s = sinf(f * 3.14159265f); return s * s;
}
// sharp sparkle flash (0..1) of pixel i
static float shSp(uint32_t i, float T, float rate, float dens) {
  const float u = T * rate + t3Hash(i * 5U + 2U), c = floorf(u), f = u - c;
  if (t3HashS((uint32_t)c + 7777U, i * 11U + 5U) >= dens) return 0.0f;
  const float q = 1.0f - f; return q * q * q;
}
// random 0..1 for pixel i that changes 'rate' times a second
static inline float shRnd(uint32_t i, float T, float rate, uint32_t salt) { return t3HashS((uint32_t)(T * rate) + salt * 977U, i); }
static T3C shHsv(float h, float s, float v) {
  h = shFr(h) * 6.0f; const int i = (int)h; const float f = h - i;
  const float p = v * (1.0f - s), q = v * (1.0f - s * f), t = v * (1.0f - s * (1.0f - f));
  float r, g, b;
  switch (i) { case 0: r = v; g = t; b = p; break; case 1: r = q; g = v; b = p; break; case 2: r = p; g = v; b = t; break;
               case 3: r = p; g = q; b = v; break; case 4: r = t; g = p; b = v; break; default: r = v; g = p; b = q; }
  return { r * 255.0f, g * 255.0f, b * 255.0f };
}

typedef void (*ShPrep)(uint8_t slot, int sec, float T, float lt);
typedef T3C (*ShPix)(uint8_t slot, int sec, const T3P& p, float T, float lt);
// runs a show with n sections: Section slider picks Auto (all sections in turn, crossfaded) or one section
static void shRun(ShPrep prep, ShPix pix, int n) {
  float T; if (!t3Time(T)) { mode_static(); return; }
  int sel = n > 1 ? (SEGMENT.intensity * (n + 1)) >> 8 : 1;                // 0 = Auto, 1..n = section
  const float len = 5.0f + SEGMENT.custom1 / 255.0f * 35.0f;               // Length of a section in Auto
  int si, prev = -1; float lt, plt = 0.0f, blend = 1.0f;
  if (sel == 0) {
    const float u = T / len, fu = floorf(u);
    si = ((int)fu) % n; lt = (u - fu) * len;
    if (lt < 1.2f && T > len) { prev = (si + n - 1) % n; blend = lt / 1.2f; plt = len + lt; }
  } else { si = sel - 1; lt = T; }
  if (prep) { prep(0, si, T, lt); if (prev >= 0) prep(1, prev, T, plt); }
  T3P p;
  for (int i = 0; i < SEGLEN; i++) {
    t3Point(i, p);
    T3C c = pix(0, si, p, T, lt);
    if (prev >= 0) c = t3Lerp(pix(1, prev, p, T, plt), c, blend);
    t3Set(i, c);
  }
}

// --- shared: blobs (gumdrops / ornaments) that pop in and fade ---
struct ShBlob { float x, y, z, fade; T3C c; };
static ShBlob shBl[2][18];
static uint8_t shBlN[2];
static void shBlobPrep(uint8_t slot, float T, float per, int n, const T3C* pal, int np) {
  int cnt = 0;
  for (int layer = 0; layer < 2; layer++) {
    const float u = T / per + layer * 0.5f, s = floorf(u), fade = sinf((u - s) * 3.14159265f);
    for (int k = 0; k < n && cnt < 18; k++) {
      uint16_t idx = (uint16_t)(t3HashS((uint32_t)s * 31U + layer * 3U, k) * SEGLEN); if (idx >= SEGLEN) idx = SEGLEN - 1;
      T3P q; t3Point(idx, q);
      ShBlob& b = shBl[slot][cnt++];
      b.x = q.x; b.y = q.y; b.z = q.z; b.fade = fade;
      b.c = pal[((uint32_t)s * 3U + k) % np];
    }
  }
  shBlN[slot] = cnt;
}
static T3C shBlobPix(uint8_t slot, const T3P& p) {
  T3C c = T3_BLACK;
  for (int k = 0; k < shBlN[slot]; k++) {
    const ShBlob& b = shBl[slot][k];
    const float d = shD3(p, b.x, b.y, b.z);
    if (d < 0.2f) c = t3Add(c, t3Mul(b.c, shG(d, 0.085f) * b.fade));
  }
  return c;
}

// --- shared: glowing points / expanding spheres, filled once per frame by a prep function ---
// each point draws a shell of radius R and soft width w (R = 0 gives a round glow)
struct ShPt { float x, y, z, R, w, fade; T3C c; };
static ShPt shPt[2][16];
static uint8_t shPtN[2];
static inline void shPtAdd(uint8_t slot, float x, float y, float z, float R, float w, float fade, const T3C& c) {
  if (shPtN[slot] >= 16) return;
  ShPt& q = shPt[slot][shPtN[slot]++];
  q.x = x; q.y = y; q.z = z; q.R = R; q.w = w; q.fade = fade; q.c = c;
}
// dens > 0 also sprinkles white glitter inside each sphere
static T3C shPtPix(uint8_t slot, const T3P& p, float T, float dens) {
  T3C c = T3_BLACK;
  for (int k = 0; k < shPtN[slot]; k++) {
    const ShPt& q = shPt[slot][k];
    const float d = shD3(p, q.x, q.y, q.z), e = d - q.R;
    if (fabsf(e) < q.w * 3.5f) c = t3Add(c, t3Mul(q.c, shG(e, q.w) * q.fade));
    if (dens > 0.0f && d < q.R && shRnd(p.i, T, 20.0f, 30 + k) < dens) c = t3Add(c, t3Mul(SH_WHT, q.fade));
  }
  return c;
}
// shells that start at random pixels of the tree; col(b, age) picks each shell's color
typedef T3C (*ShShellCol)(uint32_t b, float age);
static void shShellPrep(uint8_t slot, float T, float rate, float life, float maxR, ShShellCol col) {
  shPtN[slot] = 0; const int b0 = (int)floorf(T * rate);
  for (int b = b0 - (int)ceilf(life * rate); b <= b0; b++) {
    if (b < 0) continue;
    const uint32_t ub = (uint32_t)b + 900U;
    const float age = T - (b + t3HashS(ub, 1) * 0.5f) / rate;
    if (age < 0.0f || age > life) continue;
    uint16_t idx = (uint16_t)(t3HashS(ub, 2) * SEGLEN); if (idx >= SEGLEN) idx = SEGLEN - 1;
    T3P q; t3Point(idx, q);
    const float f = 1.0f - age / life;
    shPtAdd(slot, q.x, q.y, q.z, maxR * (1.0f - expf(-age * 3.5f)), 0.045f, f * f * 1.3f, col(ub, age));
  }
}

// --- shared: firework shells ---
struct ShBurst { float x, y, z, R, fade, age; T3C c; };
static ShBurst shBu[2][14];
static uint8_t shBuN[2];
static void shBurstPrep(uint8_t slot, float T, float rate, float life, float maxR) {
  int cnt = 0; const int b0 = (int)floorf(T * rate);
  for (int b = b0 - (int)ceilf(life * rate); b <= b0 && cnt < 14; b++) {
    if (b < 0) continue;
    const uint32_t ub = (uint32_t)b;
    const float age = T - (b + t3HashS(ub, 1) * 0.5f) / rate;
    if (age < 0.0f || age > life) continue;
    ShBurst& s = shBu[slot][cnt++];
    s.x = (t3HashS(ub, 2) - 0.5f) * 0.3f; s.y = 0.2f + t3HashS(ub, 3) * 0.6f; s.z = (t3HashS(ub, 4) - 0.5f) * 0.3f;
    s.R = maxR * (1.0f - expf(-age * 3.2f)); s.age = age;
    const float fl = 1.0f - age / life; s.fade = fl * fl;
    const float h = t3HashS(ub, 5);
    s.c = shPal ? t3Pal(h) : shHsv(h, 0.85f, 1.0f);
  }
  shBuN[slot] = cnt;
}
static T3C shBurstPix(uint8_t slot, const T3P& p, float T, bool crackle) {
  T3C c = T3_BLACK;
  for (int k = 0; k < shBuN[slot]; k++) {
    const ShBurst& s = shBu[slot][k];
    const float d = shD3(p, s.x, s.y, s.z);
    float kk = shG(d - s.R, 0.045f) * s.fade;
    if (s.age < 0.15f) kk += shG(d, 0.08f) * (1.0f - s.age / 0.15f);
    if (kk > 0.002f) c = t3Add(c, t3Lerp(t3Mul(s.c, kk), t3Mul(T3_WHITE, kk), fmaxf(0.0f, 0.4f - s.age)));
    if (crackle && s.age > 0.5f && d < s.R && shRnd(p.i, T, 22.0f, k + 1) < 0.18f) c = t3Add(c, t3Mul(shC0, s.fade * 1.4f));
  }
  return c;
}
// --- shared: rockets climbing the tree, popping at the top of their climb ---
struct ShRocket { float ang, ty, age, cx, cz; T3C c; };
static ShRocket shRo[2][3];
static uint8_t shRoN[2];
static void shRocketPrep(uint8_t slot, float T) {
  const float per = 1.3f; const int b0 = (int)floorf(T / per); int cnt = 0;
  for (int b = b0 - 2; b <= b0; b++) {
    if (b < 0) continue;
    const uint32_t ub = (uint32_t)b + 500U;
    ShRocket& r = shRo[slot][cnt++];
    r.age = T - b * per; r.ty = 0.45f + t3HashS(ub, 1) * 0.45f; r.ang = t3HashS(ub, 2) * T3_TAU;
    const float rr = t3ConeR(r.ty) * 0.6f; r.cx = cos_t(r.ang) * rr; r.cz = sin_t(r.ang) * rr;
    const float h = t3HashS(ub, 3); r.c = shPal ? t3Pal(h) : shHsv(h, 1.0f, 1.0f);
  }
  shRoN[slot] = cnt;
}
static T3C shRocketPix(uint8_t slot, const T3P& p) {
  T3C c = T3_BLACK; const float up = 1.1f;
  for (int k = 0; k < shRoN[slot]; k++) {
    const ShRocket& r = shRo[slot][k];
    const float ry = r.age * up;
    if (ry < r.ty) {
      const float da = fabsf(shAngD(p.a, r.ang));
      if (da < 0.35f) { const float dy = ry - p.y;
        if (dy > -0.03f && dy < 0.25f) c = t3Add(c, t3Mul(dy < 0.03f ? T3_WHITE : SH_GOLD, shG(da, 0.2f) * (dy < 0.03f ? 1.2f : expf(-dy * 14.0f)))); }
    } else {
      const float pa = r.age - r.ty / up;
      if (pa < 1.4f) { const float R = 0.22f * (1.0f - expf(-pa * 4.0f)), d = shD3(p, r.cx, r.ty, r.cz), f = 1.0f - pa / 1.4f;
        c = t3Add(c, t3Mul(r.c, shG(d - R, 0.05f) * f * f * 1.2f)); }
    }
  }
  return c;
}
// gold glitter streaks falling down the tree, 30 lanes around it
// ============ Show Silent Night (calm) ============
static T3C snPix(uint8_t, int sec, const T3P& p, float T, float lt) {
  switch (sec) {
    case 0: return t3Mul(shC0, 0.45f + 0.3f * sinf(T * 0.5f - p.y * 3.0f));                                              // Warm Glow
    case 1: return t3Add(t3Mul(shC0, 0.13f), t3Mul(shC1, shTw(p.i, T, 0.25f, 0.2f)));                                       // Starlight
    case 2: return t3Add(t3Mul(shC0, 0.28f), t3Mul(shC2, 0.9f * shG(p.y - (shFr(lt * 0.08f) * 1.3f - 0.15f), 0.1f)));        // Moonrise
    default: { const float n = 0.5f + 0.5f * sinf(T * 7.0f + t3Hash(p.i) * 50.0f) * sinf(T * 3.3f + t3Hash(p.i + 5U) * 40.0f);  // Candlelight
      return t3Mul(t3Lerp(SH_ORG, shC0, n), 0.3f + 0.4f * n); }
  }
}
void mode_show_silent_night(void) {
  shC0 = t3C(t3Or(SEGCOLOR(0), 0xFF8021)); shC1 = t3C(t3Or(SEGCOLOR(1), 0xFFE6BF)); shC2 = t3C(t3Or(SEGCOLOR(2), 0xB3CCFF));
  shRun(nullptr, snPix, 4);
}
static const char _data_FX_MODE_SHOW_SILENT_NIGHT[] PROGMEM = "Show Silent Night@!,Section,Length;Glow,Star,Moon;;1;sx=73,ix=0,c1=90,k0=FF8021,k1=FFE6BF,k2=B3CCFF";

// ============ Show Candy Shop (colorful) ============
static inline T3C csCandy(int k) { return shPal ? t3Pal(k / 6.0f) : SH_CANDY[k % 6]; }
static void csPrep(uint8_t slot, int sec, float T, float) {
  if (sec != 0) return;
  T3C pal[6]; for (int k = 0; k < 6; k++) pal[k] = csCandy(k);
  shBlobPrep(slot, T, 1.6f, 9, pal, 6);
}
static T3C csPix(uint8_t slot, int sec, const T3P& p, float T, float) {
  switch (sec) {
    case 0: return t3Add(t3Mul(SH_PNK, 0.06f), shBlobPix(slot, p));                                                         // Gumdrops
    case 1: { const float r = shRnd(p.i, T, 4.0f, 1);                                                                       // Sprinkles
      return t3Add(shHsv(T * 0.05f + p.y * 0.3f, 0.5f, 0.25f), t3Mul(shPal ? t3Pal(r) : shHsv(r, 1.0f, 1.0f), shSp(p.i, T, 4.0f, 0.18f) * 1.3f)); }
    case 2: { const float u = T * 0.4f + t3Hash(p.i * 3U + 11U), c = floorf(u);                                               // Jelly Beans
      const float k = fminf(1.0f, sinf((u - c) * 3.14159265f) * 3.0f);
      return t3Mul(csCandy((int)(t3HashS((uint32_t)c, p.i * 7U + 5U) * 6.0f)), 0.15f + 0.65f * k); }
    default: { const float h = p.a / T3_TAU * 2.0f + p.y * 1.5f - T * 0.15f;                                               // Lollipop Swirl
      return t3Mul(shPal ? t3Pal(h) : shHsv(h, 0.6f, 1.0f), 0.6f); }
  }
}
void mode_show_candy_shop(void) { shPal = SEGMENT.palette != 0; shRun(csPrep, csPix, 4); }
static const char _data_FX_MODE_SHOW_CANDY_SHOP[] PROGMEM = "Show Candy Shop@!,Section,Length;;!;1;sx=73,ix=0,c1=90,pal=0";

// ============ Show Classic Bulbs (colorful) ============
static inline T3C cbBulb(int k) { return shPal ? t3Pal(k / 5.0f) : SH_C9[k % 5]; }
static T3C cbPix(uint8_t, int sec, const T3P& p, float T, float) {
  switch (sec) {
    case 0: return t3Mul(cbBulb(p.i % 5), 0.8f + 0.1f * sinf(T + p.i));                                                     // C9 Steady
    case 1: return cbBulb((p.i + (uint32_t)(T * 3.0f)) % 5);                                                                // Bulb Chase
    case 2: return t3Mul(cbBulb(p.i % 5), 0.12f + 0.88f * shTw(p.i, T, 0.4f, 0.6f));                                         // Twinkle Bulbs
    default: return t3Mul(cbBulb(p.i % 5), (((uint32_t)(T * 1.2f) + p.i) & 1U) ? 0.06f : 0.85f);                            // Retro Blink
  }
}
void mode_show_classic_bulbs(void) { shPal = SEGMENT.palette != 0; shRun(nullptr, cbPix, 4); }
static const char _data_FX_MODE_SHOW_CLASSIC_BULBS[] PROGMEM = "Show Classic Bulbs@!,Section,Length;;!;1;sx=73,ix=0,c1=90,pal=0";

// ============ Show Glitter Storm (sparkling) ============
static T3C gsBombCol(uint32_t, float) { return shC2; }
static void gsPrep(uint8_t slot, int sec, float T, float) { if (sec == 3) shShellPrep(slot, T, 1.3f, 1.4f, 0.22f, gsBombCol); }
static T3C gsPix(uint8_t slot, int sec, const T3P& p, float T, float lt) {
  const T3C& red = shC0; const T3C& grn = shC1; const T3C& gold = shC2;
  switch (sec) {
    case 0: { const float lv = shFr(lt * 0.1f) * 1.15f - 0.05f;                                                             // Sparkle Fill
      return p.y < lv ? t3Add(t3Mul(gold, 0.3f), t3Mul(SH_WHT, shSp(p.i, T, 6.0f, 0.3f * shGl))) : t3Mul(SH_WHT, shSp(p.i, T, 2.0f, 0.04f * shGl)); }
    case 1: { const float b = shG(shAngD(p.a, T * 1.5f), 0.55f);                                                            // Glitter Spin
      return t3Add(t3Mul(((int)(p.y * 6.0f) & 1) ? red : grn, 0.3f), t3Mul(SH_WHT, b * (0.25f + shSp(p.i, T, 10.0f, 0.5f * shGl)))); }
    case 2: { const float ph = shFr(lt / 2.5f), k = expf(-ph * 4.0f); const int bi = ((int)floorf(lt / 2.5f)) % 3;          // Flash Burst
      const T3C& base = bi == 0 ? red : (bi == 1 ? grn : gold);
      return t3Add(t3Mul(base, 0.55f), t3Mul(SH_WHT, shRnd(p.i, T, 25.0f, 2) < 0.6f * shGl ? k * 1.2f : 0.0f)); }
    default: return t3Add(t3Mul(red, 0.12f), shPtPix(slot, p, T, 0.25f * shGl));                                               // Glitter Bombs
  }
}
void mode_show_glitter_storm(void) {
  t3XmasColors(shC0, shC1, shC2); shGl = 0.3f + SEGMENT.custom2 / 255.0f * 1.4f;
  shRun(gsPrep, gsPix, 4);
}
static const char _data_FX_MODE_SHOW_GLITTER_STORM[] PROGMEM = "Show Glitter Storm@!,Section,Length,Glitter;Red,Green,Gold;;1;sx=73,ix=0,c1=90,c2=128,k0=DC0A14,k1=0AAA28,k2=FFB428";

// ============ Show Fireworks (unique) ============
static float fwSize;
// Color Change shells: start in one color, turn into a second color as they spread
static T3C fwChangeCol(uint32_t b, float age) {
  const float h = t3HashS(b, 5), m = shSS(0.5f, 0.9f, age);
  const T3C c1 = shPal ? t3Pal(h) : shHsv(h, 1.0f, 1.0f), c2 = shPal ? t3Pal(h + 0.4f) : shHsv(h + 0.4f, 1.0f, 1.0f);
  return t3Lerp(c1, c2, m);
}
// Crossette: each shell pops, then splits into four small bursts around it
static void fwCrossPrep(uint8_t slot, float T) {
  shPtN[slot] = 0; const float rate = 0.8f, life = 2.0f; const int b0 = (int)floorf(T * rate);
  for (int b = b0 - 2; b <= b0; b++) {
    if (b < 0) continue;
    const uint32_t ub = (uint32_t)b + 1300U;
    const float age = T - b / rate;
    if (age < 0.0f || age > life) continue;
    uint16_t idx = (uint16_t)(t3HashS(ub, 2) * SEGLEN); if (idx >= SEGLEN) idx = SEGLEN - 1;
    T3P q; t3Point(idx, q);
    const float h = t3HashS(ub, 5); const T3C col = shPal ? t3Pal(h) : shHsv(h, 1.0f, 1.0f);
    if (age < 0.5f) { shPtAdd(slot, q.x, q.y, q.z, age * 0.3f * fwSize, 0.04f, 1.4f, col); continue; }
    const float f = 1.0f - age / life, a0 = t3HashS(ub, 6) * 3.14159265f, R = (age - 0.5f) * 0.12f * fwSize;
    for (int m = 0; m < 4; m++) {
      const float ang = a0 + m * 1.5707963f, off = 0.15f * fwSize;
      shPtAdd(slot, q.x + cos_t(ang) * off, q.y + ((m & 1) ? 0.08f : -0.08f), q.z + sin_t(ang) * off, R, 0.035f, f * f * 1.4f, t3Lerp(col, SH_WHT, 0.3f));
    }
  }
}
static void fwPrep(uint8_t slot, int sec, float T, float) {
  switch (sec) {
    case 0: shRocketPrep(slot, T); break;                                                  // Launch
    case 1: shBurstPrep(slot, T, 0.9f, 2.0f, 0.35f * fwSize); break;                       // Peony Bursts
    case 2: shBurstPrep(slot, T, 0.8f, 2.2f, 0.32f * fwSize); break;                       // Crackle
    case 3: shShellPrep(slot, T, 0.9f, 2.0f, 0.32f * fwSize, fwChangeCol); break;          // Color Change
    default: fwCrossPrep(slot, T); break;                                                  // Crossette
  }
}
static T3C fwPix(uint8_t slot, int sec, const T3P& p, float T, float) {
  switch (sec) {
    case 0: return shRocketPix(slot, p);
    case 1: return shBurstPix(slot, p, T, false);
    case 2: return shBurstPix(slot, p, T, true);
    case 3: return shPtPix(slot, p, T, 0.2f);
    default: return shPtPix(slot, p, T, 0.0f);
  }
}
void mode_show_fireworks(void) {
  shC0 = t3C(t3Or(SEGCOLOR(0), 0xFFB428)); shPal = SEGMENT.palette != 0;
  fwSize = 0.6f + SEGMENT.custom2 / 255.0f * 0.8f;
  shRun(fwPrep, fwPix, 5);
}
static const char _data_FX_MODE_SHOW_FIREWORKS[] PROGMEM = "Show Fireworks@!,Section,Length,Size;Crackle;!;1;sx=73,ix=0,c1=90,c2=128,pal=0,k0=FFB428";

// ============ Christmas-color shows (Red, Green, Gold color slots) ============
// ---- Show Holly Jolly ----
static void hjPrep(uint8_t slot, int sec, float T, float) { if (sec == 3) shBlobPrep(slot, T, 1.4f, 8, &shC0, 1); }
static T3C hjPix(uint8_t slot, int sec, const T3P& p, float T, float) {
  const T3C& red = shC0; const T3C& grn = shC1; const T3C& gold = shC2;
  switch (sec) {
    case 0: { const uint32_t k = p.i / 5U;                                                                                   // Holly Berries
      return t3Hash(k * 23U + 7U) < 0.3f ? t3Mul(red, 0.35f + 0.65f * shTw(k + 5000U, T, 0.3f, 0.9f)) : t3Mul(grn, 0.3f + 0.25f * t3Hash(p.i * 11U)); }
    case 1: return t3Add(t3Lerp(red, grn, shSS(-0.3f, 0.3f, sinf(T * 0.7f + p.y * 2.0f))), t3Mul(SH_WHT, shSp(p.i, T, 4.0f, 0.05f)));  // Red-Green Swap
    case 2: { const float s = shFr(p.a / T3_TAU + p.y * 3.0f - T * 0.3f);                                                     // Gold Ribbon
      return fabsf(s - 0.5f) < 0.08f ? t3Add(t3Mul(gold, 0.9f), t3Mul(SH_WHT, shSp(p.i, T, 6.0f, 0.3f))) : t3Mul(shFr(p.y * 5.0f) < 0.5f ? grn : red, 0.45f); }
    default: return t3Add(t3Add(t3Mul(grn, 0.28f), shBlobPix(slot, p)), t3Mul(SH_WHT, shSp(p.i, T, 4.0f, 0.04f)));           // Berry Pop
  }
}
void mode_show_holly_jolly(void) { t3XmasColors(shC0, shC1, shC2); shRun(hjPrep, hjPix, 4); }
static const char _data_FX_MODE_SHOW_HOLLY_JOLLY[] PROGMEM = "Show Holly Jolly@!,Section,Length;Red,Green,Gold;;1;sx=73,ix=0,c1=90,k0=DC0A14,k1=0AAA28,k2=FFB428";

// ---- Show Santa's Sleigh ----
// Rudolph's Nose: the nose and its fading trail, as 8 glowing points along its path
static void ssPrep(uint8_t slot, int sec, float T, float) {
  if (sec != 3) return;
  shPtN[slot] = 0;
  for (int k = 0; k < 8; k++) {
    const float tt = T - k * 0.06f, a = tt * 1.7f, y = 0.5f + 0.4f * sinf(tt * 0.63f), r = t3ConeR(y);
    shPtAdd(slot, cos_t(a) * r, y, sin_t(a) * r, 0.0f, 0.05f, k == 0 ? 1.8f : 0.7f * expf(-k * 0.35f), shC0);
  }
}
static T3C ssPix(uint8_t slot, int sec, const T3P& p, float T, float lt) {
  const T3C& red = shC0; const T3C& grn = shC1; const T3C& gold = shC2;
  switch (sec) {
    case 0: { const float hy = shFr(lt * 0.1f) * 1.1f - 0.05f, ha = hy * 5.0f * T3_TAU, r = t3ConeR(fmaxf(0.0f, hy));        // Sleigh Ride
      const float d = shD3(p, cos_t(ha) * r, hy, sin_t(ha) * r);
      const T3C c = p.y < hy ? t3Add(t3Mul(red, 0.6f), t3Mul(gold, shSp(p.i, T, 4.0f, 0.08f))) : t3Mul(grn, 0.25f);
      return t3Add(c, t3Mul(t3Lerp(gold, SH_WHT, 0.4f), shG(d, 0.07f) * 1.6f)); }
    case 1: { const float lv = 1.03f - shFr(lt / 5.0f) * 1.1f;                                                                // Chimney Drop
      return t3Add(p.y > lv ? red : t3Mul(grn, 0.45f), t3Mul(gold, shG(p.y - lv, 0.03f) * 1.2f)); }
    case 2: { const float sx = 0.28f * sinf(T * 0.7f), sy = 0.55f + 0.25f * sinf(T * 0.35f), dx = p.x - sx, dy = p.y - sy; // Starry Flight
      const float tail = cosf(T * 0.7f) > 0.0f ? -1.0f : 1.0f;
      T3C c = t3Add(SH_NIGHT, t3Mul(SH_WHT, shSp(p.i, T, 1.0f, 0.08f)));
      c = t3Add(c, t3Mul(t3Lerp(gold, SH_WHT, 0.3f), shG(sqrtf(dx * dx + dy * dy), 0.045f) * 1.6f));
      if (dx * tail > 0.0f && fabsf(dy) < 0.04f) c = t3Add(c, t3Mul(gold, expf(-fabsf(dx) * 9.0f) * (0.3f + shSp(p.i, T, 10.0f, 0.5f))));
      return c; }
    default: return t3Add(t3Mul(grn, 0.15f), shPtPix(slot, p, T, 0.0f));                                                     // Rudolph's Nose
  }
}
void mode_show_santas_sleigh(void) { t3XmasColors(shC0, shC1, shC2); shRun(ssPrep, ssPix, 4); }
static const char _data_FX_MODE_SHOW_SANTAS_SLEIGH[] PROGMEM = "Show Santa's Sleigh@!,Section,Length;Red,Green,Gold;;1;sx=73,ix=0,c1=90,k0=DC0A14,k1=0AAA28,k2=FFB428";

// ---- Show Christmas Morning (calm) ----
static void cmPrep(uint8_t slot, int sec, float T, float) {
  if (sec != 2) return;
  const T3C pal[3] = { t3Mul(shC0, 0.7f), t3Mul(shC2, 0.7f), t3Mul(shC1, 0.7f) };
  shBlobPrep(slot, T, 4.0f, 7, pal, 3);
}
static T3C cmPix(uint8_t slot, int sec, const T3P& p, float T, float lt) {
  const T3C& red = shC0; const T3C& grn = shC1; const T3C& gold = shC2;
  switch (sec) {
    case 0: return t3Add(t3Add(t3Mul(grn, 0.12f), t3Mul(gold, 0.6f * shSS(0.0f, 0.35f, shFr(lt * 0.05f) * 1.4f - p.y))),    // First Light
                         t3Mul(SH_WHT, shTw(p.i, T, 0.3f, 0.06f) * 0.6f));
    case 1: { const int k = (int)(t3Hash(p.i * 19U + 4U) * 3.0f);                                                            // Cozy Twinkle
      return t3Add(t3Mul(grn, 0.16f), t3Mul(k == 0 ? red : (k == 1 ? gold : SH_WHT), shTw(p.i, T, 0.3f, 0.3f))); }
    case 2: return t3Add(t3Mul(grn, 0.08f), shBlobPix(slot, p));                                                             // Gift Glow
    case 3: { const float fv = shFr(p.y * 6.0f + T * 0.03f), fh = shFr(p.a / T3_TAU * 6.0f + T * 0.02f);                    // Pajama Plaid
      const bool v = fv < 0.5f, h = fh < 0.5f;
      const T3C c = (v && h) ? t3Mul(red, 0.45f) : ((v || h) ? t3Mul(t3Lerp(red, grn, 0.5f), 0.28f) : t3Mul(grn, 0.2f));
      return t3Add(c, t3Mul(gold, 0.25f * (shG(fv - 0.5f, 0.03f) + shG(fh - 0.5f, 0.03f)))); }
    default: {                                                                                                               // Ribbon Unwrap
      // the ribbon unwinds from the top to show the red gift, then wraps back up
      const float ph = shFr(T * 0.05f), lv = ph < 0.5f ? 1.05f - ph * 2.3f : -0.1f + (ph - 0.5f) * 2.3f;
      if (p.y > lv) return t3Add(t3Mul(red, 0.4f), t3Mul(SH_WHT, shSp(p.i, T, 1.5f, 0.05f)));
      return fabsf(shFr(p.a / T3_TAU + p.y * 3.0f) - 0.5f) < 0.1f ? t3Mul(gold, 0.7f) : t3Mul(grn, 0.22f); }
  }
}
void mode_show_christmas_morning(void) { t3XmasColors(shC0, shC1, shC2); shRun(cmPrep, cmPix, 5); }
static const char _data_FX_MODE_SHOW_CHRISTMAS_MORNING[] PROGMEM = "Show Christmas Morning@!,Section,Length;Red,Green,Gold;;1;sx=73,ix=0,c1=90,k0=DC0A14,k1=0AAA28,k2=FFB428";

// ---- Show North Pole Spectacular (unique 3D) ----
static T3C npPix(uint8_t, int sec, const T3P& p, float T, float) {
  const T3C& red = shC0; const T3C& grn = shC1; const T3C& gold = shC2;
  switch (sec) {
    case 0: { const float s = p.x * cos_t(T * 0.8f) + (p.y - 0.5f) * 0.25f + p.z * sin_t(T * 0.8f);                          // Color Planes
      return t3Add(t3Mul(s > 0.0f ? red : grn, 0.8f), t3Mul(SH_WHT, shG(s, 0.02f))); }
    case 1: { const float s1 = p.x * cos_t(T * 0.8f) + p.z * sin_t(T * 0.8f), s2 = (p.y - 0.5f) * 0.6f + p.x * sinf(T * 0.5f) * 0.5f;  // Twin Planes
      const T3C c = s1 > 0.0f ? (s2 > 0.0f ? red : gold) : (s2 > 0.0f ? grn : t3Mul(SH_WHT, 0.7f));
      return t3Add(t3Mul(c, 0.75f), t3Mul(SH_WHT, shG(s1, 0.02f) + shG(s2, 0.02f))); }
    case 2: { const float u = T * 0.3f; const int k = (int)floorf(u); const float lv = 1.05f - shFr(u) * 1.15f;           // Plane Drop
      const T3C C[3] = { red, grn, gold };
      return t3Add(t3Mul(p.y > lv ? C[k % 3] : C[(k + 2) % 3], 0.75f), t3Mul(SH_WHT, shG(p.y - lv, 0.02f))); }
    default: {                                                                                                               // Plane Sweep
      // the plane sweeps right, then left; each pass paints the next color behind it
      const float w = T * 0.6f, s = p.x - 0.3f * sinf(w); const int n = (int)floorf(w / 3.14159265f + 0.5f);
      const T3C C[3] = { red, grn, gold };
      const bool behind = (n & 1) ? s > 0.0f : s < 0.0f;
      const T3C& c = behind ? C[n % 3] : C[(n + 2) % 3];
      return t3Add(t3Mul(c, 0.75f), t3Mul(SH_WHT, shG(s, 0.02f) + (behind ? expf(-fabsf(s) * 12.0f) * shSp(p.i, T, 10.0f, 0.6f) : 0.0f))); }
  }
}
void mode_show_north_pole(void) { t3XmasColors(shC0, shC1, shC2); shRun(nullptr, npPix, 4); }
static const char _data_FX_MODE_SHOW_NORTH_POLE[] PROGMEM = "Show North Pole Spectacular@!,Section,Length;Red,Green,Gold;;1;sx=73,ix=0,c1=90,k0=DC0A14,k1=0AAA28,k2=FFB428";
// AI: end
// AI: end
// AI: end
// AI: end
// AI: end
// AI: end
// AI: end


void WS2812FX::setupEffectData() {
  // Solid must be first! (assuming vector is empty upon call to setup)
  _mode.push_back(&mode_static);
  _modeData.push_back(_data_FX_MODE_STATIC);
  // fill reserved word in case there will be any gaps in the array
  for (size_t i=1; i<_modeCount; i++) {
    _mode.push_back(&mode_static);
    _modeData.push_back(_data_RESERVED);
  }
  // now replace all pre-allocated effects
  // Sound-reactive effects removed on this branch to free effect slots for custom effects:
  //   Akemi, Blurz, DJ Light, Freqmap, Freqmatrix, Freqpixels, Freqwave, Funky Plank, GEQ, Gravcenter, Gravcentric, Gravfreq, Gravimeter, Juggles, Matripix, Midnoise, Noisefire, Noisemeter, Noisemove, PS Blobs, PS GEQ 1D, PS GEQ 2D, PS GEQ Nova, PS Sonic Boom, PS Sonic Stream, PS Spray, PS Springy, Pixels, Pixelwave, Plasmoid, Puddlepeak, Puddles, Ripple Peak, Rocktaves, Swirl, Waterfall, Waverly
  // Removed to free effect slots (2D-only effects hidden on this 1D tree, plus a few 1D effects that do little on a tree):
  //   Black Hole, Blobs, Colored Bursts, Crazy Bees, DNA, DNA Spiral, Distortion Waves, Drift, Drift Rose, Firenoise, Frizzles, Game Of Life, Ghost Rider, Hiphotic, ICU, Julia, Lissajous, Loading, Matrix, Metaballs, Noise2D, Octopus, PS Attractor, PS Ballpit, PS Box, PS Fire, PS Fireworks, PS Fuzzy Noise, PS Galaxy, PS Ghost Rider, PS Impact, PS Volcano, PS Vortex, PS Waterfall, Percent, Plasma Ball, Polar Lights, Pulser, Rotozoomer, Scrolling Text, Sindots, Soap, Spaceships, Squared Swirl, Sun Radiation, TV Simulator, Tartan, Traffic Light, Washing Machine, Waving Cell
  addEffect(FX_MODE_COPY, &mode_copy_segment, _data_FX_MODE_COPY);
  addEffect(FX_MODE_SPARKLE_BUILD_DRAIN, &mode_sparkle_build_drain, _data_FX_MODE_SPARKLE_BUILD_DRAIN);
  addEffect(FX_MODE_CHASE_FIREWORK_FILL, &mode_chase_firework_fill, _data_FX_MODE_CHASE_FIREWORK_FILL);
  addEffect(FX_MODE_HALLOWEEN_CAULDRON, &mode_halloween_cauldron, _data_FX_MODE_HALLOWEEN_CAULDRON);
  addEffect(FX_MODE_HALLOWEEN_GHOSTS, &mode_halloween_ghosts, _data_FX_MODE_HALLOWEEN_GHOSTS);
  addEffect(FX_MODE_HALLOWEEN_HAUNTED_EYES, &mode_halloween_haunted_eyes, _data_FX_MODE_HALLOWEEN_HAUNTED_EYES);
  addEffect(FX_MODE_HALLOWEEN_SPIDERS, &mode_halloween_spiders, _data_FX_MODE_HALLOWEEN_SPIDERS);
  addEffect(FX_MODE_HALLOWEEN_HEART, &mode_halloween_heart, _data_FX_MODE_HALLOWEEN_HEART);
  addEffect(FX_MODE_XMAS_CANDYCANE, &mode_xmas_candycane, _data_FX_MODE_XMAS_CANDYCANE);
  addEffect(FX_MODE_XMAS_SNOWMAN, &mode_xmas_snowman, _data_FX_MODE_XMAS_SNOWMAN);
  addEffect(FX_MODE_XMAS_SANTA, &mode_xmas_santa, _data_FX_MODE_XMAS_SANTA);
  addEffect(FX_MODE_XMAS_PLAID, &mode_xmas_plaid, _data_FX_MODE_XMAS_PLAID);
  addEffect(FX_MODE_XMAS_DRESSED, &mode_xmas_dressed, _data_FX_MODE_XMAS_DRESSED);
  addEffect(FX_MODE_XMAS_FROST, &mode_xmas_frost, _data_FX_MODE_XMAS_FROST);
  addEffect(FX_MODE_XMAS_LIGHTSHOW, &mode_xmas_lightshow, _data_FX_MODE_XMAS_LIGHTSHOW);
  addEffect(FX_MODE_XMAS_BREATH, &mode_xmas_breath, _data_FX_MODE_XMAS_BREATH);
  addEffect(FX_MODE_XMAS_SHIMMERWIPE, &mode_xmas_shimmerwipe, _data_FX_MODE_XMAS_SHIMMERWIPE);
  addEffect(FX_MODE_XMAS_TWINKLESWAP, &mode_xmas_twinkleswap, _data_FX_MODE_XMAS_TWINKLESWAP);
  addEffect(FX_MODE_XMAS_SNOWGLOBE, &mode_xmas_snowglobe, _data_FX_MODE_XMAS_SNOWGLOBE);
  addEffect(FX_MODE_XMAS_AURORA, &mode_xmas_aurora, _data_FX_MODE_XMAS_AURORA);
  addEffect(FX_MODE_XMAS_TINSEL, &mode_xmas_tinsel, _data_FX_MODE_XMAS_TINSEL);
  addEffect(FX_MODE_EGG_PLATTER, &mode_egg_platter, _data_FX_MODE_EGG_PLATTER);
  addEffect(FX_MODE_EGG_PIPING, &mode_egg_piping, _data_FX_MODE_EGG_PIPING);
  addEffect(FX_MODE_EGG_PAPRIKA, &mode_egg_paprika, _data_FX_MODE_EGG_PAPRIKA);
  addEffect(FX_MODE_EGG_HATCH, &mode_egg_hatch, _data_FX_MODE_EGG_HATCH);
  addEffect(FX_MODE_SAX_BRASS, &mode_sax_brass, _data_FX_MODE_SAX_BRASS);
  addEffect(FX_MODE_SAX_WAVES, &mode_sax_waves, _data_FX_MODE_SAX_WAVES);
  addEffect(FX_MODE_SAX_CLUB, &mode_sax_club, _data_FX_MODE_SAX_CLUB);
  addEffect(FX_MODE_SAX_RIFF, &mode_sax_riff, _data_FX_MODE_SAX_RIFF);
  addEffect(FX_MODE_PICKLE_FIZZ, &mode_pickle_fizz, _data_FX_MODE_PICKLE_FIZZ);
  addEffect(FX_MODE_PICKLE_DILL, &mode_pickle_dill, _data_FX_MODE_PICKLE_DILL);
  addEffect(FX_MODE_PICKLE_STORM, &mode_pickle_storm, _data_FX_MODE_PICKLE_STORM);
  addEffect(FX_MODE_PICKLE_HUNT, &mode_pickle_hunt, _data_FX_MODE_PICKLE_HUNT);
  addEffect(FX_MODE_TREE_MAPPER, &mode_tree_mapper, _data_FX_MODE_TREE_MAPPER);
  // AI: below section was generated by an AI
  // 3D effects for the mapped tree reuse slots freed by removing the sound-reactive effects
  addEffect(FX_MODE_3D_RISING_PLANE, &mode_3d_rising_plane, _data_FX_MODE_3D_RISING_PLANE);
  addEffect(FX_MODE_3D_TILTED_SWEEP, &mode_3d_tilted_sweep, _data_FX_MODE_3D_TILTED_SWEEP);
  addEffect(FX_MODE_3D_LIGHTHOUSE, &mode_3d_lighthouse, _data_FX_MODE_3D_LIGHTHOUSE);
  addEffect(FX_MODE_3D_STARBURST, &mode_3d_starburst, _data_FX_MODE_3D_STARBURST);
  addEffect(FX_MODE_3D_AURORA_CLOUDS, &mode_3d_aurora_clouds, _data_FX_MODE_3D_AURORA_CLOUDS);
  addEffect(FX_MODE_FRZ_FROST_BLOOM, &mode_frz_frost_bloom, _data_FX_MODE_FRZ_FROST_BLOOM);
  addEffect(FX_MODE_FRZ_ICE_PALACE, &mode_frz_ice_palace, _data_FX_MODE_FRZ_ICE_PALACE);
  addEffect(FX_MODE_FRZ_NORTHERN_LIGHTS, &mode_frz_northern_lights, _data_FX_MODE_FRZ_NORTHERN_LIGHTS);
  addEffect(FX_MODE_FRZ_SNOWFLAKE_BURST, &mode_frz_snowflake_burst, _data_FX_MODE_FRZ_SNOWFLAKE_BURST);
  addEffect(FX_MODE_FRZ_ICE_STAIRCASE, &mode_frz_ice_staircase, _data_FX_MODE_FRZ_ICE_STAIRCASE);
  addEffect(FX_MODE_3D_CHRISTMAS_VINTAGE_BULBS, &mode_3d_christmas_vintage_bulbs, _data_FX_MODE_3D_CHRISTMAS_VINTAGE_BULBS);
  addEffect(FX_MODE_3D_CHRISTMAS_CANDLE_BREEZE, &mode_3d_christmas_candle_breeze, _data_FX_MODE_3D_CHRISTMAS_CANDLE_BREEZE);
  addEffect(FX_MODE_3D_CHRISTMAS_ORNAMENT_BLOOM, &mode_3d_christmas_ornament_bloom, _data_FX_MODE_3D_CHRISTMAS_ORNAMENT_BLOOM);
  addEffect(FX_MODE_3D_CHRISTMAS_KALEIDOSCOPE, &mode_3d_christmas_crystal_kaleidoscope, _data_FX_MODE_3D_CHRISTMAS_KALEIDOSCOPE);
  addEffect(FX_MODE_3D_CHRISTMAS_SHOOTING_STARS, &mode_3d_christmas_shooting_stars, _data_FX_MODE_3D_CHRISTMAS_SHOOTING_STARS);
  addEffect(FX_MODE_3D_CHRISTMAS_PRESENT_PILE, &mode_3d_christmas_present_pile, _data_FX_MODE_3D_CHRISTMAS_PRESENT_PILE);
  addEffect(FX_MODE_3D_CHRISTMAS_SNOW_FILL, &mode_3d_christmas_snow_fill, _data_FX_MODE_3D_CHRISTMAS_SNOW_FILL);
  addEffect(FX_MODE_3D_CHRISTMAS_MAGIC_WAND, &mode_3d_christmas_magic_wand, _data_FX_MODE_3D_CHRISTMAS_MAGIC_WAND);
  addEffect(FX_MODE_3D_CHRISTMAS_BACK_GLOW, &mode_3d_christmas_back_glow, _data_FX_MODE_3D_CHRISTMAS_BACK_GLOW);
  addEffect(FX_MODE_3D_CHRISTMAS_NORTH_STAR, &mode_3d_christmas_north_star, _data_FX_MODE_3D_CHRISTMAS_NORTH_STAR);
  addEffect(FX_MODE_3D_CHRISTMAS_SUGARPLUM, &mode_3d_christmas_sugarplum, _data_FX_MODE_3D_CHRISTMAS_SUGARPLUM);
  addEffect(FX_MODE_3D_CHRISTMAS_HEARTH, &mode_3d_christmas_hearth, _data_FX_MODE_3D_CHRISTMAS_HEARTH);
  addEffect(FX_MODE_USA_WAVING_FLAG, &mode_usa_waving_flag, _data_FX_MODE_USA_WAVING_FLAG);
  addEffect(FX_MODE_USA_HALO_DROP, &mode_usa_halo_drop, _data_FX_MODE_USA_HALO_DROP);
  // AI: below section was generated by an AI
  addEffect(FX_MODE_3D_WAVE_ROLL, &mode_3d_wave_roll, _data_FX_MODE_3D_WAVE_ROLL);
  addEffect(FX_MODE_3D_WAVE_POUR, &mode_3d_wave_pour, _data_FX_MODE_3D_WAVE_POUR);
  addEffect(FX_MODE_3D_WAVE_BREAKERS, &mode_3d_wave_breakers, _data_FX_MODE_3D_WAVE_BREAKERS);
  addEffect(FX_MODE_3D_WAVE_OCEAN_SWIRL, &mode_3d_wave_ocean_swirl, _data_FX_MODE_3D_WAVE_OCEAN_SWIRL);
  addEffect(FX_MODE_TG_FALLING_LEAVES, &mode_tg_falling_leaves, _data_FX_MODE_TG_FALLING_LEAVES);
  addEffect(FX_MODE_TG_GRATITUDE_GLOW, &mode_tg_gratitude_glow, _data_FX_MODE_TG_GRATITUDE_GLOW);
  addEffect(FX_MODE_F2X_LEAF_TO_SNOW, &mode_f2x_leaf_to_snow, _data_FX_MODE_F2X_LEAF_TO_SNOW);
  addEffect(FX_MODE_F2X_HARVEST_HOLLY, &mode_f2x_harvest_holly, _data_FX_MODE_F2X_HARVEST_HOLLY);
  addEffect(FX_MODE_F2X_WIND_SWEEP, &mode_f2x_wind_sweep, _data_FX_MODE_F2X_WIND_SWEEP);
  addEffect(FX_MODE_F2X_LIGHTS_POP, &mode_f2x_lights_pop, _data_FX_MODE_F2X_LIGHTS_POP);
  addEffect(FX_MODE_F2X_CIDER_CANDY, &mode_f2x_cider_candy, _data_FX_MODE_F2X_CIDER_CANDY);
  addEffect(FX_MODE_F2X_TREE_LIGHTING, &mode_f2x_tree_lighting, _data_FX_MODE_F2X_TREE_LIGHTING);
  addEffect(FX_MODE_3D_RAINDROP_RIPPLES, &mode_3d_raindrop_ripples, _data_FX_MODE_3D_RAINDROP_RIPPLES);
  addEffect(FX_MODE_3D_LIGHT_SCULPTURE, &mode_3d_light_sculpture, _data_FX_MODE_3D_LIGHT_SCULPTURE);
  addEffect(FX_MODE_3D_XMAS_SWEATER, &mode_3d_xmas_sweater, _data_FX_MODE_3D_XMAS_SWEATER);
  addEffect(FX_MODE_3D_XMAS_MIRROR, &mode_3d_xmas_mirror, _data_FX_MODE_3D_XMAS_MIRROR);
  addEffect(FX_MODE_3D_XMAS_QUILT, &mode_3d_xmas_quilt, _data_FX_MODE_3D_XMAS_QUILT);
  addEffect(FX_MODE_3D_XMAS_GOLD_FOIL, &mode_3d_xmas_gold_foil, _data_FX_MODE_3D_XMAS_GOLD_FOIL);
  addEffect(FX_MODE_3D_XMAS_WRAPPING_PAPER, &mode_3d_xmas_wrapping_paper, _data_FX_MODE_3D_XMAS_WRAPPING_PAPER);
  addEffect(FX_MODE_3D_XMAS_POINSETTIA, &mode_3d_xmas_poinsettia, _data_FX_MODE_3D_XMAS_POINSETTIA);
  addEffect(FX_MODE_3D_XMAS_VELVET_SWAGS, &mode_3d_xmas_velvet_swags, _data_FX_MODE_3D_XMAS_VELVET_SWAGS);
  addEffect(FX_MODE_3D_XMAS_CARDINALS, &mode_3d_xmas_cardinals, _data_FX_MODE_3D_XMAS_CARDINALS);
  // Light Show effects
  addEffect(FX_MODE_SHOW_SILENT_NIGHT, &mode_show_silent_night, _data_FX_MODE_SHOW_SILENT_NIGHT);
  addEffect(FX_MODE_SHOW_CANDY_SHOP, &mode_show_candy_shop, _data_FX_MODE_SHOW_CANDY_SHOP);
  addEffect(FX_MODE_SHOW_CLASSIC_BULBS, &mode_show_classic_bulbs, _data_FX_MODE_SHOW_CLASSIC_BULBS);
  addEffect(FX_MODE_SHOW_GLITTER_STORM, &mode_show_glitter_storm, _data_FX_MODE_SHOW_GLITTER_STORM);
  addEffect(FX_MODE_SHOW_FIREWORKS, &mode_show_fireworks, _data_FX_MODE_SHOW_FIREWORKS);
  addEffect(FX_MODE_SHOW_HOLLY_JOLLY, &mode_show_holly_jolly, _data_FX_MODE_SHOW_HOLLY_JOLLY);
  addEffect(FX_MODE_SHOW_SANTAS_SLEIGH, &mode_show_santas_sleigh, _data_FX_MODE_SHOW_SANTAS_SLEIGH);
  addEffect(FX_MODE_SHOW_CHRISTMAS_MORNING, &mode_show_christmas_morning, _data_FX_MODE_SHOW_CHRISTMAS_MORNING);
  addEffect(FX_MODE_SHOW_NORTH_POLE, &mode_show_north_pole, _data_FX_MODE_SHOW_NORTH_POLE);
  // AI: end
  // AI: end

  // --- 1D non-audio effects ---
  addEffect(FX_MODE_BLINK, &mode_blink, _data_FX_MODE_BLINK);
  addEffect(FX_MODE_BREATH, &mode_breath, _data_FX_MODE_BREATH);
  addEffect(FX_MODE_COLOR_WIPE, &mode_color_wipe, _data_FX_MODE_COLOR_WIPE);
  addEffect(FX_MODE_COLOR_WIPE_RANDOM, &mode_color_wipe_random, _data_FX_MODE_COLOR_WIPE_RANDOM);
  addEffect(FX_MODE_RANDOM_COLOR, &mode_random_color, _data_FX_MODE_RANDOM_COLOR);
  addEffect(FX_MODE_COLOR_SWEEP, &mode_color_sweep, _data_FX_MODE_COLOR_SWEEP);
  addEffect(FX_MODE_DYNAMIC, &mode_dynamic, _data_FX_MODE_DYNAMIC);
  addEffect(FX_MODE_RAINBOW, &mode_rainbow, _data_FX_MODE_RAINBOW);
  addEffect(FX_MODE_RAINBOW_CYCLE, &mode_rainbow_cycle, _data_FX_MODE_RAINBOW_CYCLE);
  addEffect(FX_MODE_SCAN, &mode_scan, _data_FX_MODE_SCAN);
  addEffect(FX_MODE_DUAL_SCAN, &mode_dual_scan, _data_FX_MODE_DUAL_SCAN);
  addEffect(FX_MODE_FADE, &mode_fade, _data_FX_MODE_FADE);
  addEffect(FX_MODE_THEATER_CHASE, &mode_theater_chase, _data_FX_MODE_THEATER_CHASE);
  addEffect(FX_MODE_THEATER_CHASE_RAINBOW, &mode_theater_chase_rainbow, _data_FX_MODE_THEATER_CHASE_RAINBOW);
  addEffect(FX_MODE_RUNNING_LIGHTS, &mode_running_lights, _data_FX_MODE_RUNNING_LIGHTS);
  addEffect(FX_MODE_SAW, &mode_saw, _data_FX_MODE_SAW);
  addEffect(FX_MODE_TWINKLE, &mode_twinkle, _data_FX_MODE_TWINKLE);
  addEffect(FX_MODE_DISSOLVE, &mode_dissolve, _data_FX_MODE_DISSOLVE);
  addEffect(FX_MODE_DISSOLVE_RANDOM, &mode_dissolve_random, _data_FX_MODE_DISSOLVE_RANDOM);
  addEffect(FX_MODE_FLASH_SPARKLE, &mode_flash_sparkle, _data_FX_MODE_FLASH_SPARKLE);
  addEffect(FX_MODE_HYPER_SPARKLE, &mode_hyper_sparkle, _data_FX_MODE_HYPER_SPARKLE);
  addEffect(FX_MODE_STROBE, &mode_strobe, _data_FX_MODE_STROBE);
  addEffect(FX_MODE_STROBE_RAINBOW, &mode_strobe_rainbow, _data_FX_MODE_STROBE_RAINBOW);
  addEffect(FX_MODE_MULTI_STROBE, &mode_multi_strobe, _data_FX_MODE_MULTI_STROBE);
  addEffect(FX_MODE_BLINK_RAINBOW, &mode_blink_rainbow, _data_FX_MODE_BLINK_RAINBOW);
  addEffect(FX_MODE_ANDROID, &mode_android, _data_FX_MODE_ANDROID);
  addEffect(FX_MODE_CHASE_COLOR, &mode_chase_color, _data_FX_MODE_CHASE_COLOR);
  addEffect(FX_MODE_CHASE_RANDOM, &mode_chase_random, _data_FX_MODE_CHASE_RANDOM);
  addEffect(FX_MODE_CHASE_RAINBOW, &mode_chase_rainbow, _data_FX_MODE_CHASE_RAINBOW);
  addEffect(FX_MODE_CHASE_FLASH, &mode_chase_flash, _data_FX_MODE_CHASE_FLASH);
  addEffect(FX_MODE_CHASE_FLASH_RANDOM, &mode_chase_flash_random, _data_FX_MODE_CHASE_FLASH_RANDOM);
  addEffect(FX_MODE_CHASE_RAINBOW_WHITE, &mode_chase_rainbow_white, _data_FX_MODE_CHASE_RAINBOW_WHITE);
  addEffect(FX_MODE_COLORFUL, &mode_colorful, _data_FX_MODE_COLORFUL);
  addEffect(FX_MODE_COLOR_SWEEP_RANDOM, &mode_color_sweep_random, _data_FX_MODE_COLOR_SWEEP_RANDOM);
  addEffect(FX_MODE_RUNNING_COLOR, &mode_running_color, _data_FX_MODE_RUNNING_COLOR);
  addEffect(FX_MODE_AURORA, &mode_aurora, _data_FX_MODE_AURORA);
  addEffect(FX_MODE_COLORCLOUDS, &mode_ColorClouds, _data_FX_MODE_COLORCLOUDS);
  addEffect(FX_MODE_RUNNING_RANDOM, &mode_running_random, _data_FX_MODE_RUNNING_RANDOM);
  addEffect(FX_MODE_LARSON_SCANNER, &mode_larson_scanner, _data_FX_MODE_LARSON_SCANNER);
  addEffect(FX_MODE_RAIN, &mode_rain, _data_FX_MODE_RAIN);
  addEffect(FX_MODE_PRIDE_2015, &mode_pride_2015, _data_FX_MODE_PRIDE_2015);
  addEffect(FX_MODE_COLORWAVES, &mode_colorwaves, _data_FX_MODE_COLORWAVES);
  addEffect(FX_MODE_FIREWORKS, &mode_fireworks, _data_FX_MODE_FIREWORKS);
  addEffect(FX_MODE_TETRIX, &mode_tetrix, _data_FX_MODE_TETRIX);
  addEffect(FX_MODE_FIRE_FLICKER, &mode_fire_flicker, _data_FX_MODE_FIRE_FLICKER);
  addEffect(FX_MODE_GRADIENT, &mode_gradient, _data_FX_MODE_GRADIENT);
  addEffect(FX_MODE_FAIRY, &mode_fairy, _data_FX_MODE_FAIRY);
  addEffect(FX_MODE_TWO_DOTS, &mode_two_dots, _data_FX_MODE_TWO_DOTS);
  addEffect(FX_MODE_FAIRYTWINKLE, &mode_fairytwinkle, _data_FX_MODE_FAIRYTWINKLE);
  addEffect(FX_MODE_RUNNING_DUAL, &mode_running_dual, _data_FX_MODE_RUNNING_DUAL);
  #ifdef WLED_ENABLE_GIF
  addEffect(FX_MODE_IMAGE, &mode_image, _data_FX_MODE_IMAGE);
  #endif
  addEffect(FX_MODE_TRICOLOR_CHASE, &mode_tricolor_chase, _data_FX_MODE_TRICOLOR_CHASE);
  addEffect(FX_MODE_TRICOLOR_WIPE, &mode_tricolor_wipe, _data_FX_MODE_TRICOLOR_WIPE);
  addEffect(FX_MODE_TRICOLOR_FADE, &mode_tricolor_fade, _data_FX_MODE_TRICOLOR_FADE);
  addEffect(FX_MODE_LIGHTNING, &mode_lightning, _data_FX_MODE_LIGHTNING);
  addEffect(FX_MODE_DUAL_LARSON_SCANNER, &mode_dual_larson_scanner, _data_FX_MODE_DUAL_LARSON_SCANNER);
  addEffect(FX_MODE_RANDOM_CHASE, &mode_random_chase, _data_FX_MODE_RANDOM_CHASE);
  addEffect(FX_MODE_OSCILLATE, &mode_oscillate, _data_FX_MODE_OSCILLATE);
  addEffect(FX_MODE_JUGGLE, &mode_juggle, _data_FX_MODE_JUGGLE);
  addEffect(FX_MODE_PALETTE, &mode_palette, _data_FX_MODE_PALETTE);
  addEffect(FX_MODE_BPM, &mode_bpm, _data_FX_MODE_BPM);
  addEffect(FX_MODE_FILLNOISE8, &mode_fillnoise8, _data_FX_MODE_FILLNOISE8);
  addEffect(FX_MODE_NOISE16_1, &mode_noise16_1, _data_FX_MODE_NOISE16_1);
  addEffect(FX_MODE_NOISE16_2, &mode_noise16_2, _data_FX_MODE_NOISE16_2);
  addEffect(FX_MODE_NOISE16_3, &mode_noise16_3, _data_FX_MODE_NOISE16_3);
  addEffect(FX_MODE_NOISE16_4, &mode_noise16_4, _data_FX_MODE_NOISE16_4);
  addEffect(FX_MODE_COLORTWINKLE, &mode_colortwinkle, _data_FX_MODE_COLORTWINKLE);
  addEffect(FX_MODE_LAKE, &mode_lake, _data_FX_MODE_LAKE);
  addEffect(FX_MODE_METEOR, &mode_meteor, _data_FX_MODE_METEOR);
  //addEffect(FX_MODE_METEOR_SMOOTH, &mode_meteor_smooth, _data_FX_MODE_METEOR_SMOOTH); // merged with mode_meteor 
  addEffect(FX_MODE_RAILWAY, &mode_railway, _data_FX_MODE_RAILWAY);
  addEffect(FX_MODE_RIPPLE, &mode_ripple, _data_FX_MODE_RIPPLE);
  addEffect(FX_MODE_TWINKLEFOX, &mode_twinklefox, _data_FX_MODE_TWINKLEFOX);
  addEffect(FX_MODE_TWINKLECAT, &mode_twinklecat, _data_FX_MODE_TWINKLECAT);
  addEffect(FX_MODE_HALLOWEEN_EYES, &mode_halloween_eyes, _data_FX_MODE_HALLOWEEN_EYES);
  addEffect(FX_MODE_STATIC_PATTERN, &mode_static_pattern, _data_FX_MODE_STATIC_PATTERN);
  addEffect(FX_MODE_TRI_STATIC_PATTERN, &mode_tri_static_pattern, _data_FX_MODE_TRI_STATIC_PATTERN);
  addEffect(FX_MODE_SPOTS, &mode_spots, _data_FX_MODE_SPOTS);
  addEffect(FX_MODE_SPOTS_FADE, &mode_spots_fade, _data_FX_MODE_SPOTS_FADE);
  addEffect(FX_MODE_COMET, &mode_comet, _data_FX_MODE_COMET);
  #if defined(WLED_PS_DONT_REPLACE_1D_FX) || defined(WLED_PS_DONT_REPLACE_2D_FX)
  addEffect(FX_MODE_FIRE_2012, &mode_fire_2012, _data_FX_MODE_FIRE_2012);
  addEffect(FX_MODE_EXPLODING_FIREWORKS, &mode_exploding_fireworks, _data_FX_MODE_EXPLODING_FIREWORKS);
  #endif
  addEffect(FX_MODE_SPARKLE, &mode_sparkle, _data_FX_MODE_SPARKLE);
  addEffect(FX_MODE_GLITTER, &mode_glitter, _data_FX_MODE_GLITTER);
  addEffect(FX_MODE_SOLID_GLITTER, &mode_solid_glitter, _data_FX_MODE_SOLID_GLITTER);
  addEffect(FX_MODE_MULTI_COMET, &mode_multi_comet, _data_FX_MODE_MULTI_COMET);  
  #ifdef WLED_PS_DONT_REPLACE_1D_FX
  addEffect(FX_MODE_ROLLINGBALLS, &mode_rolling_balls, _data_FX_MODE_ROLLINGBALLS);
  addEffect(FX_MODE_STARBURST, &mode_starburst, _data_FX_MODE_STARBURST);
  addEffect(FX_MODE_DANCING_SHADOWS, &mode_dancing_shadows, _data_FX_MODE_DANCING_SHADOWS);
  #endif
  addEffect(FX_MODE_CANDLE, &mode_candle, _data_FX_MODE_CANDLE);
  addEffect(FX_MODE_BOUNCINGBALLS, &mode_bouncing_balls, _data_FX_MODE_BOUNCINGBALLS);
  addEffect(FX_MODE_POPCORN, &mode_popcorn, _data_FX_MODE_POPCORN);
  addEffect(FX_MODE_DRIP, &mode_drip, _data_FX_MODE_DRIP);
  addEffect(FX_MODE_SINELON, &mode_sinelon, _data_FX_MODE_SINELON);
  addEffect(FX_MODE_SINELON_DUAL, &mode_sinelon_dual, _data_FX_MODE_SINELON_DUAL);
  addEffect(FX_MODE_SINELON_RAINBOW, &mode_sinelon_rainbow, _data_FX_MODE_SINELON_RAINBOW);
  addEffect(FX_MODE_PLASMA, &mode_plasma, _data_FX_MODE_PLASMA);
  addEffect(FX_MODE_RIPPLE_RAINBOW, &mode_ripple_rainbow, _data_FX_MODE_RIPPLE_RAINBOW);
  addEffect(FX_MODE_HEARTBEAT, &mode_heartbeat, _data_FX_MODE_HEARTBEAT);
  addEffect(FX_MODE_PACIFICA, &mode_pacifica, _data_FX_MODE_PACIFICA);
  addEffect(FX_MODE_CANDLE_MULTI, &mode_candle_multi, _data_FX_MODE_CANDLE_MULTI);
  addEffect(FX_MODE_SUNRISE, &mode_sunrise, _data_FX_MODE_SUNRISE);
  addEffect(FX_MODE_PHASED, &mode_phased, _data_FX_MODE_PHASED);
  addEffect(FX_MODE_TWINKLEUP, &mode_twinkleup, _data_FX_MODE_TWINKLEUP);
  addEffect(FX_MODE_NOISEPAL, &mode_noisepal, _data_FX_MODE_NOISEPAL);
  addEffect(FX_MODE_SINEWAVE, &mode_sinewave, _data_FX_MODE_SINEWAVE);
  addEffect(FX_MODE_PHASEDNOISE, &mode_phased_noise, _data_FX_MODE_PHASEDNOISE);
  addEffect(FX_MODE_FLOW, &mode_flow, _data_FX_MODE_FLOW);
  addEffect(FX_MODE_CHUNCHUN, &mode_chunchun, _data_FX_MODE_CHUNCHUN);  
  addEffect(FX_MODE_BLENDS, &mode_blends, _data_FX_MODE_BLENDS);
  addEffect(FX_MODE_DYNAMIC_SMOOTH, &mode_dynamic_smooth, _data_FX_MODE_DYNAMIC_SMOOTH);
  addEffect(FX_MODE_PACMAN, &mode_pacman, _data_FX_MODE_PACMAN);
  addEffect(FX_MODE_SLOW_TRANSITION, &mode_slow_transition, _data_FX_MODE_SLOW_TRANSITION);

  // --- 1D audio effects ---
  addEffect(FX_MODE_PERLINMOVE, &mode_perlinmove, _data_FX_MODE_PERLINMOVE);
  addEffect(FX_MODE_FLOWSTRIPE, &mode_FlowStripe, _data_FX_MODE_FLOWSTRIPE);
  addEffect(FX_MODE_WAVESINS, &mode_wavesins, _data_FX_MODE_WAVESINS);
  addEffect(FX_MODE_SHIMMER, &mode_shimmer, _data_FX_MODE_SHIMMER);

  // --- 2D  effects ---
#ifndef WLED_DISABLE_2D

  #ifdef WLED_PS_DONT_REPLACE_2D_FX
  #endif


  //non audio

#ifndef WLED_DISABLE_PARTICLESYSTEM2D
#endif // WLED_DISABLE_PARTICLESYSTEM2D
#endif // WLED_DISABLE_2D

#ifndef WLED_DISABLE_PARTICLESYSTEM1D
addEffect(FX_MODE_PSDRIP, &mode_particleDrip, _data_FX_MODE_PARTICLEDRIP);
addEffect(FX_MODE_PSPINBALL, &mode_particlePinball, _data_FX_MODE_PSPINBALL); //potential replacement for: bouncing balls, rollingballs, popcorn
addEffect(FX_MODE_PSDANCINGSHADOWS, &mode_particleDancingShadows, _data_FX_MODE_PARTICLEDANCINGSHADOWS);
addEffect(FX_MODE_PSFIREWORKS1D, &mode_particleFireworks1D, _data_FX_MODE_PS_FIREWORKS1D);
addEffect(FX_MODE_PSSPARKLER, &mode_particleSparkler, _data_FX_MODE_PS_SPARKLER);
addEffect(FX_MODE_PSHOURGLASS, &mode_particleHourglass, _data_FX_MODE_PS_HOURGLASS);
addEffect(FX_MODE_PS1DSPRAY, &mode_particle1Dspray, _data_FX_MODE_PS_1DSPRAY);
addEffect(FX_MODE_PSBALANCE, &mode_particleBalance, _data_FX_MODE_PS_BALANCE);
addEffect(FX_MODE_PSCHASE, &mode_particleChase, _data_FX_MODE_PS_CHASE);
addEffect(FX_MODE_PSSTARBURST, &mode_particleStarburst, _data_FX_MODE_PS_STARBURST);
addEffect(FX_MODE_PSFIRE1D, &mode_particleFire1D, _data_FX_MODE_PS_FIRE1D);
#endif // WLED_DISABLE_PARTICLESYSTEM1D

}
