#ifndef LCD_H
#define LCD_H

#include "driver/gpio.h"


//=====================[LCD Pin Configurations]=====================
#define LCD_RS           GPIO_NUM_18
#define LCD_EN           GPIO_NUM_9
#define LCD_D4           GPIO_NUM_3
#define LCD_D5           GPIO_NUM_1
#define LCD_D6           GPIO_NUM_8
#define LCD_D7           GPIO_NUM_0


//=====================[LCD Configuration Constants]=====================
#define MAX_DISPLAY_LINES             20



#endif