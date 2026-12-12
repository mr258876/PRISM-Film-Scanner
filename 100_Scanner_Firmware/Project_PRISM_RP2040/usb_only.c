// SPDX-License-Identifier: MIT

#include "tusb.h"

// Enumeration probe only. Leave all scanner GPIOs, including FLAGD, as inputs.
int main(void)
{
    tusb_init();
    while (true)
    {
        tud_task();
    }
}
