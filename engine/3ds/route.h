#ifndef SA3DS_ROUTE_H
#define SA3DS_ROUTE_H
/* Developer route learning; ordinary play leaves the EOF hook null. */
extern volatile int sa3ds_route_paused;
void sa3ds_route_start(void);
void sa3ds_screenshot(void);
#endif
