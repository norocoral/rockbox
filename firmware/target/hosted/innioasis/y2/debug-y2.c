/*
 * Innioasis Y2 (Reborn / Y2Linux) Debug Screen
 */
#include <stdbool.h>
#include "config.h"
#include "debug.h"
#include "button.h"
#include "lcd.h"
#include "font.h"
#include "system.h"

bool dbg_hw_info(void)
{
    lcd_clear_display();
    lcd_puts(0, 0, "Innioasis Y2 (Reborn)");
    lcd_puts(0, 1, "SoC: MediaTek MT6582");
    lcd_puts(0, 2, "OS:  Y2Linux (Reborn base)");
    lcd_puts(0, 3, "SD:  /media/sd");
    lcd_puts(0, 4, "Int: /media/internal");
    lcd_puts(0, 6, "Press any key to exit");
    lcd_update();

    while (button_get(true) & BUTTON_REL)
        ;
    return false;
}

bool dbg_ports(void)
{
    return dbg_hw_info();
}
