#pragma once
/* shows the boot menu; out gets the boot-args to use (MENU_LINE bytes). wait_s 0: no menu, out = base */
int menu_boot(const char *base, char *out, unsigned wait_s);
