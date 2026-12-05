// The 30 fps mode's display lock (present_lock.c): the present timer (objects.c present_pace) in step with a 60 Hz
// display's vsyncs, from when the Vulkan backend saw each image shown (device.c's present waiter).
#pragma once
#include <stdbool.h>
#include <stdint.h>

// the present waiter's thread only (all the estimate's state is its own):
void plock_reset(double refresh_hz, bool immediate);  // a new swapchain: start over (refresh: the display mode's, 0 unknown)
void plock_shown(uint64_t id, uint64_t present_ns, uint64_t shown_ns);  // present id was shown at shown_ns (present_ns: when it was
// ready - its vkQueuePresentKHR, or the GPU finishing it when that came later: device.c)
void plock_missed(void);  // a present not seen shown (a wait that ran out): the spacing chain starts over
// any thread:
void plock_unlock(void);  // the timer as before until the estimate locks again (a swapchain being made)
// the pacer (present_pace, interval 2): the next frame's period in ns, 0 when not locked (then 2 x 16.67 ms as before)
uint64_t plock_period30(void);
void plock_rephase(void);  // the pacer started its timer over (a frame over a period late): a new phase to steer to
