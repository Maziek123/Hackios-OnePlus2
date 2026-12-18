#pragma once
/* op2_keyboard.m: call once UIKit may be loaded; does nothing in SpringBoard or without UIKit */
void op2_keyboard_fix(void (*log)(const char *line));
