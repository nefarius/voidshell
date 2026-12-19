#include "stubs/ps5_sdk.h"
#include <stddef.h>

int sceKernelSendNotificationRequest(int a, void *b, size_t c, int d)
{
    (void)a; (void)b; (void)c; (void)d;
    return 0;
}

void apply_fan_control(void)
{
}
