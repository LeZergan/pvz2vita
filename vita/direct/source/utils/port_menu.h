#ifndef PVZ2_PORT_MENU_H
#define PVZ2_PORT_MENU_H
/* Opens the boot settings screen if requested; never returns after it opens. */
void pvz2_port_menu(void);
/* The same, split around boot work: start() polls the launch chord on a
 * thread, finish() waits for that window and opens the screen if needed. */
void pvz2_port_menu_start(void);
void pvz2_port_menu_finish(void);
#endif
