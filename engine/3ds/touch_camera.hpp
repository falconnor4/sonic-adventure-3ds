#pragma once
#include <stdint.h>

// Pixel deltas accumulate until the camera task consumes them.
struct TouchCamera {
    bool consumeL = false;
    bool enabled = true, active = false, down = false, drag = false;
    bool pending = false, pair = false, zooming = false, reset = false;
    int sensitivity = 100, sx = 1, sy = 1;
    int x = 0, y = 0, tapX = 0, tapY = 0, dx = 0, dy = 0, zoom = 0;
    uint64_t start = 0, released = 0, lastFrame = 0;

    void clear() {
        consumeL = active = down = drag = pending = pair = reset = zooming = false;
        dx = dy = zoom = 0;
    }

    void sample(uint64_t now, bool held, int px, int py, bool shoulder) {
        if (!shoulder) consumeL = false;
        if (pending && now - released > 300) pending = false;
        if (held && !down) {
            start = now;
            x = px;
            y = py;
            pair = pending && (x-tapX)*(x-tapX)+(y-tapY)*(y-tapY) <= 900;
            pending = false;
            down = true;
            consumeL = zooming = shoulder;
        } else if (held) {
            int u = px-x, v = py-y;
            if (u*u+v*v >= 25) drag = true;
            if (drag) {
                if (zooming) zoom += v;
                else { dx += u; dy += v; }
                x = px;
                y = py;
            }
        } else if (down) {
            if (!drag && !zooming && now-start <= 300) {
                if (pair) reset = true;
                else {
                    pending = true;
                    released = now;
                    tapX = x;
                    tapY = y;
                }
            }
            down = drag = pair = zooming = false;
        }
    }
};
