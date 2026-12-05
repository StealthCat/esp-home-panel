#pragma once
/* Hardware start-up result, without pulling in the LCD/touch driver headers. */

/* Empty string when the board started normally, otherwise a description of
 * the fault for the settings page (e.g. an I2C bus held by an accessory). */
const char *board_7c_problem(void);
