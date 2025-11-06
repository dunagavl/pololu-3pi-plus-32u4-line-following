/*
 * main.c — 3pi+ 32U4 Line Follower (PD) + OLED HUD (no buttons)
 * Deps: motors.h/.c, line_sensors.h/.c, OLED.h/.c, font.c
 */

#define F_CPU 16000000UL

#include <avr/io.h>
#include <util/delay.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>

#include "motors.h"
#include "line_sensors.h"
#include "OLED.h"   // your bit-banged SSD1306-ish driver (with getGlyphColumn)

/* ---------------- Edition-style parameters ---------------- */
static uint16_t maxSpeed;
static int16_t  minSpeed;
static uint16_t baseSpeed;
static uint16_t calibrationSpeed;
static uint16_t proportional; // P * 256
static uint16_t derivative;   // D * 256
static uint16_t integral;  // I * 256

int32_t i_acc = 0;             // integral accumulator (sum of error)
const int16_t I_TERM_MAX = 150; // limit the I contribution in "speed units"


static void selectStandard(void)
{
    maxSpeed         = 100;
    minSpeed         = 0;
    baseSpeed        = maxSpeed;
    calibrationSpeed = 60;
    proportional     = 24;    // 3/8
	integral      = 16;
    derivative       = 256;   // 1
}

/* Uncomment to try other presets
static void selectHyper(void)
{
    maxSpeed         = 100;
    minSpeed         = 0;
    baseSpeed        = maxSpeed;
    calibrationSpeed = 50;
    proportional     = 64;
    derivative       = 256;
}
static void selectTurtle(void)
{
    maxSpeed         = 400;
    minSpeed         = 0;
    baseSpeed        = 400;
    calibrationSpeed = 120;
    proportional     = 64;
    derivative       = 256;
}
*/

/* ---------------- Small utils ---------------- */
static inline int16_t clamp16(int16_t x, int16_t lo, int16_t hi)
{
    if (x < lo) return lo;
    if (x > hi) return hi;
    return x;
}

/* ---------------- OLED helpers (draw text anywhere) ----------------
   Your OLED driver already exposes getGlyphColumn() and low-level write.
   We add minimal positioning + ASCII rendering without touching the driver.
*/

static void oled_set_cursor(uint8_t page, uint8_t col /*0..127*/)
{
    OLED_commandMode();
    OLED_write(SET_PAGE_ADDR | (page & 0x0F));
    OLED_write(SET_COL_ADDR_HIGH | ((col >> 4) & 0x0F));
    OLED_write(SET_COL_ADDR_LOW  | (col & 0x0F));
    OLED_dataMode();
}

static void oled_write_char(char c)
{
    for (uint8_t x = 0; x < 5; x++)
    {
        uint8_t col = getGlyphColumn((uint8_t)c, x);
        OLED_write(col);
    }
    OLED_write(0); // 1px spacing
}

static void oled_write_string_at(uint8_t page, uint8_t col, const char *s)
{
    oled_set_cursor(page, col);
    while (*s)
    {
        oled_write_char(*s++);
    }
}

// quick clear of a single 128x8 page (no flicker like full clear)
static void oled_clear_page(uint8_t page)
{
    OLED_commandMode();
    OLED_write(SET_PAGE_ADDR | (page & 0x0F));
    OLED_write(SET_COL_ADDR_HIGH | 0);
    OLED_write(SET_COL_ADDR_LOW  | 2); // match your clear offset style
    OLED_dataMode();
    for (uint8_t i = 0; i < 128; i++) { OLED_write(0); }
}

static void oled_begin(void)
{
    OLED_init();
    OLED_reset();
    OLED_clearDisplayRam();
    OLED_configureDefault();
    // Splash
    oled_write_string_at(0, 0, "Line PID");
    oled_write_string_at(1, 0, "Calibrating");
}

/* ---------------- Main ---------------- */
int main(void)
{
    // Init subsystems
    line_sensors_init();   // Timer3 + emitter pin; default timeout 4000us
    motors_init(400);      // Timer1 20kHz (ICR1=400), signed speeds +/-400
    // motors_flipLeft(true); motors_flipRight(true); // if wiring requires it

    selectStandard();      // choose preset
    oled_begin();

    _delay_ms(300);        // small settle

    // -------- Auto-calibration (emitters ON), no buttons --------
    line_calibrate_reset();
    for (uint16_t i = 0; i < 80; i++)
    {
        // show simple spinner on OLED during calib
        if ((i % 8) == 0) { oled_clear_page(1); oled_write_string_at(1, 0, "Calibrating"); }
        if ((i % 8) == 4) { oled_write_string_at(1, 84, "\\|/-"[ (i/4) & 3 ] == 0 ? "-" : "\\"); }

        if (i > 20 && i <= 60)
        {
            // spin right
            motors_set_speeds(-(int16_t)calibrationSpeed, (int16_t)calibrationSpeed);
        }
        else
        {
            // spin left
            motors_set_speeds((int16_t)calibrationSpeed, -(int16_t)calibrationSpeed);
        }

        line_calibrate(LS_MODE_On);   // does 10 reads per call (Pololu semantics)
        _delay_ms(10);
    }
    motors_set_speeds(0, 0);

    // HUD header
    oled_clear_page(0);
    oled_clear_page(1);
    oled_write_string_at(0, 0, "RUN");
    oled_write_string_at(0, 32, "P:");
    oled_write_string_at(0, 80, "E:");
    oled_write_string_at(1, 0, "L:");
    oled_write_string_at(1, 64, "R:");

    // -------- PID control loop --------
    int16_t lastError = 0;
    uint16_t values[NUM_SENSORS];
    char buf[12];

    while (1)
    {
	    // 0..4000 position for black line
	    uint16_t position = line_readLineBlack(values, LS_MODE_On);
	    int16_t  error    = (int16_t)position - 2000;

	    // --- P and D (fixed-point: /256 via >>8) ---
	    int16_t p_term = (int16_t)(((int32_t)error - 0          ) * (int32_t)proportional >> 8);
	    int16_t d_term = (int16_t)(((int32_t)error - (int32_t)lastError) * (int32_t)derivative   >> 8);

	    // --- I update (accumulate error per loop) ---
	    // Optional: freeze/bleed I when "line lost" (prevents windup on blank floor)
	    uint32_t sumCal = (uint32_t)values[0]+values[1]+values[2]+values[3]+values[4];
	    if (sumCal > 200) {
		    i_acc += error;           // integrate
		    } else {
		    // light bleed when line is lost (prevents stale I from steering forever)
		    i_acc -= (i_acc >> 3);    // ~12.5% decay per cycle
	    }

	    // Compute I term in speed units, with clamp and back-calc (anti-windup)
	    int32_t i_term32 = ((int32_t)integral * i_acc) >> 8;   // still signed 32
	    if (i_term32 > I_TERM_MAX) {
		    i_term32 = I_TERM_MAX;
		    if (integral) i_acc = ((int32_t)I_TERM_MAX << 8) / integral;   // back-calc
		    } else if (i_term32 < -I_TERM_MAX) {
		    i_term32 = -I_TERM_MAX;
		    if (integral) i_acc = -((int32_t)I_TERM_MAX << 8) / integral;  // back-calc
	    }
	    int16_t i_term = (int16_t)i_term32;

	    // --- Combine PID ---
	    int16_t speedDiff = p_term + d_term + i_term;
	    lastError = error;

	    // --- Convert to motor commands ---
	    int16_t left  = (int16_t)baseSpeed + speedDiff;
	    int16_t right = (int16_t)baseSpeed - speedDiff;

	    // Optional conditional integration: if we're saturating, don't wind up further.
	    // (This is extra safety; you can keep it or remove it.)
	    bool saturating =
	    (left  >= (int16_t)maxSpeed) || (right >= (int16_t)maxSpeed) ||
	    (left  <= (int16_t)minSpeed) || (right <= (int16_t)minSpeed);
	    if (saturating) {
		    // Nudge integrator a little toward reducing saturation
		    // (simple form; fine to comment out if you prefer)
		    i_acc -= (i_acc >> 4); // gentle bleed
	    }

	    left  = clamp16(left,  minSpeed, (int16_t)maxSpeed);
	    right = clamp16(right, minSpeed, (int16_t)maxSpeed);
	    motors_set_speeds(left, right);

	    // ------- OLED HUD update (~10 Hz) -------
	    oled_write_string_at(0, 48, "     ");
	    snprintf(buf, sizeof(buf), "%4u", (unsigned)position);
	    oled_write_string_at(0, 48, buf);

	    oled_write_string_at(0, 96, "     ");
	    snprintf(buf, sizeof(buf), "%4d", (int)error);
	    oled_write_string_at(0, 96, buf);

	    oled_write_string_at(1, 16, "     ");
	    snprintf(buf, sizeof(buf), "%3d", (int)left);
	    oled_write_string_at(1, 16, buf);

	    oled_write_string_at(1, 80, "     ");
	    snprintf(buf, sizeof(buf), "%3d", (int)right);
	    oled_write_string_at(1, 80, buf);

	    _delay_ms(100); // loop period (affects effective I action!)
    }

}
