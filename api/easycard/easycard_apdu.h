#pragma once

#include <stdint.h>

/* SELECT by name of the EasyCard application, AID A000000322100701
   (RID A000000322 = Taipei Smart Card Corp.). Used by the auto scene to
   recognise the card and by the plugin to read it. */
static const uint8_t easycard_select_apdu[] =
    {0x00, 0xA4, 0x04, 0x00, 0x08, 0xA0, 0x00, 0x00, 0x03, 0x22, 0x10, 0x07, 0x01, 0x00};
