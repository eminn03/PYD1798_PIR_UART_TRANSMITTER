#ifndef CRC_H
#define CRC_H

#include <stdint.h>
#include <stdbool.h>


uint16_t CCITT_16(const uint8_t* rx_buff, uint8_t len);


#endif
