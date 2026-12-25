# PYD1798 PIR UART Transmitter

This repository holds bare-metal C firmware for the STM32C071RBTx microcontroller. It reads raw data from a PYD1798 digital PIR sensor over a single-wire bit-banged line, packs the reading into an 8-byte binary frame with a CRC-16 checksum, and sends it out over `USART1` every 15 ms.

The project is generated with STM32CubeMX and built with CMake, Ninja, and `arm-none-eabi-gcc`. Most of the folder tree is standard ST HAL and CMSIS boilerplate, while the actual application lives in a handful of small C modules under `Core/Src/` and `Core/Inc/`.

## Hardware and pinout

The MCU runs at 48 MHz off the internal HSI oscillator (`HSIDiv = 1`, `SYSCLK_DIV1`, `HCLK_DIV1`, `APB1_DIV1`), so `TIM3` and `USART1` both see a 48 MHz clock before prescaling.

| Pin / Peripheral | Configuration | What it does | 
| ----- | ----- | ----- | 
| `PB0` | GPIO, direction toggled in software | Single-wire data line to the PYD1798 sensor. `pirInit()` clears the internal pull-up/pull-down bits in `GPIOB->PUPDR`. | 
| `PB6` | `USART1_TX` (`GPIO_AF0_USART1`) | Transmits the 8-byte binary packet at 115200 baud, 8N1, no hardware flow control, FIFO disabled. | 
| `PB7` | `USART1_RX` (`GPIO_AF0_USART1`) | Configured as asynchronous RX by CubeMX. Not read anywhere in the current firmware. | 
| `PA6` | GPIO Output (push-pull, low speed) | Driven low at startup in `MX_GPIO_Init()`. Nothing toggles it afterwards. | 
| `TIM3` | Internal clock, `Prescaler = 47`, `Period = 65535` | Gives a 1 MHz counter (1 µs per tick) for the blocking delays inside `delay.c`. | 
| `DMA1_Channel1` | Memory-to-peripheral, linked to `USART1_TX` | Enabled and linked inside `stm32c0xx_hal_msp.c`, though `uartTx.c` currently sends via interrupt mode instead of DMA. | 

## How the firmware runs

After reset, `main()` runs `HAL_Init()`, sets up the 48 MHz HSI clock, and calls the CubeMX init functions for GPIO, DMA, `TIM3`, and `USART1`. From there it hands the hardware handles to the application modules (`delayInit(&htim3)`, `pirInit()`, `uartTxInit(&huart1)`) and drops into an infinite loop that only calls `dispatchPirData()`.

`dispatchPirData()` keeps a `static uint32_t timer` and compares `HAL_GetTick() - timer` against `dispatchDelay` (15 ms). Until 15 ms have passed, it returns right away. Once the interval expires, it updates `timer`, reads the sensor on `PB0`, builds the 8-byte frame with its CRC, and kicks off a non-blocking UART transmission.

```mermaid
flowchart TD
    A([Reset / Boot]) --> B[HAL_Init and SystemClock_Config<br/>48 MHz HSI]
    B --> C[CubeMX init<br/>GPIO, DMA, TIM3, USART1]
    C --> D[App init<br/>delayInit, pirInit, uartTxInit]
    D --> E{HAL_GetTick - timer >= 15 ms?}
    E -- No --> E
    E -- Yes --> F[timer = HAL_GetTick]
    F --> G[pirGetData on PB0]
    G --> G1[Output HIGH 120 us, then LOW 1 us]
    G1 --> G2[Loop 2 x 14 bits MSB-first<br/>LOW 1 us -> HIGH 1 us -> Input -> wait 7 us -> sample IDR]
    G2 --> G3[Stop pulse: LOW output, release to input]
    G3 --> H[dataProcProcessData<br/>Fill header, address, pirValue]
    H --> I[CCITT_16 over bytes 0..4<br/>poly 0x1021, seed 0x0000]
    I --> J[uartTxTransmitText<br/>memcpy to txBuff, HAL_UART_Transmit_IT]
    J --> E

```

## Reading the PYD1798 over PB0

The PYD1798 doesn't use I2C or SPI; it uses a custom single-wire serial line where the host drives the clock edge and then releases the pin so the sensor can pull the line to represent each bit.

To start a readout, `pirGetData()` switches `PB0` to output mode, drives it high for 120 µs, and pulls it low for 1 µs (`tDL`). Next, it runs two nested loops (`2` words, `14` bits each, MSB first):

* Pull `PB0` low and make sure it's set as an output, then wait 1 µs.

* Drive `PB0` high and wait 1 µs.

* Switch `PB0` back to input mode and wait 7 µs (`tDH + tBS`).

* Shift `tempData` left by one and read `GPIO_PinGetInputValue(GPIOB, GPIO_PIN_0) & 0x01`.

The first 14-bit word goes into `data[0]` (`pirValue`) and the second into `data[1]` (`tempValue`). Once both words are clocked out, the firmware sends a stop pulse by forcing the pin low as an output and immediately releasing it back to input mode.

Counting only the explicit `delayUs()` calls, one readout spends 120 µs + 1 µs + (28 × 9 µs) = 373 µs in the timing loop, plus a small amount of CPU overhead for direction switching and shifting.

That direction switching happens fast because `GPIO.c` skips the HAL GPIO calls and writes directly to `MODER`, `BSRR`, `BRR`, and `IDR`. `TIM3` drives the microsecond timing in `delay.c`: with a 48 MHz input clock and `Prescaler = 47`, the counter increments once per microsecond (`48,000,000 / (47 + 1) = 1 MHz`). Each call to `delayUs()` resets the counter to zero and spins until it reaches the requested count.

## UART frame format and CRC

Every 15 ms, `dataProcProcessData()` populates an 8-byte buffer defined in `dataDefinitions.h` and `dispatcher.c`. The values are big-endian (MSB first).

| Byte | Enum name | Value | Meaning | 
| ----- | ----- | ----- | ----- | 
| `0` | `DATA_IDX_STRT` | `0x02` | Start-of-frame marker (`DATA_STRT`). | 
| `1` | `DATA_IDX_LEN` | `0x08` | Total frame length in bytes (`DATA_LEN`). | 
| `2` | `DATA_IDX_DEV_ADDR` | `0x10` | Hardcoded device address (`DATA_DEV_ADDR`). | 
| `3` | `DATA_IDX_PIR_MS` | `pirData >> 8` | Upper byte of `pirValue`. | 
| `4` | `DATA_IDX_PIR_LS` | `pirData & 0xFF` | Lower byte of `pirValue`. | 
| `5` | `DATA_IDX_CRC_MS` | `crc >> 8` | Upper byte of CRC-16/CCITT. | 
| `6` | `DATA_IDX_CRC_LS` | `crc & 0xFF` | Lower byte of CRC-16/CCITT. | 
| `7` | `DATA_IDX_END` | `0x03` | End-of-frame marker (`DATA_END`). | 

Notice that `pirValue` is a 14-bit value stored in a `uint16_t`, so the top two bits of byte 3 are always zero unless something upstream changes.

`CCITT_16()` in `crc.c` calculates the checksum over the first 5 bytes (`DATA_LEN - 3`, covering start, length, address, and the two PIR bytes). It uses the standard `0x1021` polynomial with an initial value of `0x0000` and no final XOR or bit reflection:

```c
uint16_t crc = 0x0000;
for (int i = 0; i < len; i++) {
    crc ^= ((uint16_t)rx_buff[i] << 8);
    for (int bit = 0; bit < 8; bit++) {
        if (crc & 0x8000)
            crc = (crc << 1) ^ 0x1021;
        else
            crc = crc << 1;
    }
}

```

On the receiving end, look for `0x02` followed by length `0x08` and address `0x10`, check that byte 7 is `0x03`, and run the same CRC-16 calculation across bytes `0` through `4` to compare against bytes `5` and `6`. At 115200 baud (8N1, 10 bits per byte), an 8-byte frame takes roughly 0.7 ms to shift out on the wire.

## Project structure

```text
PYD1798_PIR_UART_TRANSMITTER/
├── CMakeLists.txt                     # Top-level build, user sources, .hex/.bin post-build
├── CMakePresets.json                  # Debug and Release presets using Ninja
├── PIR_SENSOR_UART_TRANSMITTER.ioc    # STM32CubeMX pinout, clock, and peripheral setup
├── STM32C071xx_FLASH.ld               # Linker script for STM32C071xx
├── startup_stm32c071xx.s              # Cortex-M0+ startup code and vector table
├── cmake/
│   ├── gcc-arm-none-eabi.cmake        # GNU Arm Embedded toolchain definition
│   ├── starm-clang.cmake              # ST Arm Clang toolchain definition
│   └── stm32cubemx/CMakeLists.txt     # Generated HAL/CMSIS source list and flags
├── Core/
│   ├── Inc/
│   │   ├── dataDefinitions.h          # BUFFER_SIZE, delimiters, address, DataIndex_t
│   │   ├── dataProc.h                 # dataProcProcessData() prototype
│   │   ├── dispatcher.h               # dispatchPirData() prototype
│   │   ├── pir.h                      # PirData_t struct and sensor read API
│   │   ├── uartTx.h                   # UART wrapper (forward-declares UART_HandleTypeDef)
│   │   ├── crc.h                      # CCITT_16() prototype
│   │   ├── delay.h                    # delayInit() and delayUs() prototypes
│   │   ├── GPIO.h                     # Register-level GPIO helpers and typedefs
│   │   ├── main.h                     # CubeMX application header
│   │   ├── stm32c0xx_hal_conf.h       # Enabled STM32 HAL drivers
│   │   └── stm32c0xx_it.h             # Interrupt handler declarations
│   └── Src/
│       ├── main.c                     # Reset flow, 48 MHz HSI config, peripheral init, loop
│       ├── dispatcher.c               # 15 ms HAL_GetTick() scheduler
│       ├── pir.c                      # PYD1798 single-wire bit-bang readout
│       ├── dataProc.c                 # Builds the 8-byte frame and appends CRC-16
│       ├── uartTx.c                   # Copies data into txBuff and calls HAL_UART_Transmit_IT
│       ├── crc.c                      # Bitwise CCITT-16 (poly 0x1021, init 0x0000)
│       ├── delay.c                    # TIM3-backed busy-wait microsecond delay
│       ├── GPIO.c                     # Direct MODER/BSRR/BRR/IDR register access
│       ├── stm32c0xx_hal_msp.c        # Pin mux, USART1 and DMA1_Channel1 setup
│       ├── stm32c0xx_it.c             # SysTick, DMA1_Channel1, and USART1 IRQ handlers
│       ├── syscalls.c                 # Newlib syscall stubs
│       ├── sysmem.c                   # _sbrk heap stub
│       └── system_stm32c0xx.c         # CMSIS SystemInit()
└── Drivers/
    ├── CMSIS/                         # ARM Cortex-M0+ CMSIS headers
    └── STM32C0xx_HAL_Driver/          # ST HAL and LL drivers

```

## Building the firmware

You need CMake 3.22 or newer, Ninja, and the GNU Arm Embedded toolchain (`arm-none-eabi-gcc` and `arm-none-eabi-objcopy`) available in your `PATH`. `CMakePresets.json` already defines both `Debug` and `Release` configurations:

```bash
cmake --preset Debug
cmake --build --preset Debug

```

Swap `Debug` for `Release` if you want an optimized build. Outputs go into `build/Debug/` or `build/Release/`. After linking the ELF, a `POST_BUILD` step in `CMakeLists.txt` automatically produces Intel HEX and raw binary images alongside it:

* `PYD1798_PIR_UART_TRANSMITTER.elf`

* `PYD1798_PIR_UART_TRANSMITTER.hex`

* `PYD1798_PIR_UART_TRANSMITTER.bin`

The top-level `CMakeLists.txt` enables `-Wall -Wextra -Wshadow` (with `-Werror` currently commented out). It also enables `CMAKE_EXPORT_COMPILE_COMMANDS`, so tools like `clangd` can pick up the include paths right away.

## Notes from the code

A few details are easier to spot after reading through the modules:

`pirGetData()` actually clocks out both 14-bit words from the sensor and returns them in `PirData_t` (`pirValue` and `tempValue`). Right now, `dispatcher.c` only uses `.pirValue` and drops `.tempValue`. If you ever want temperature data over UART, the readout code is already doing the work; you'd only need to widen the frame in `dataDefinitions.h` and `dataProc.c`.

In `uartTx.h`, `UART_HandleTypeDef` is forward-declared (`typedef struct __UART_HandleTypeDef UART_HandleTypeDef;`) instead of pulling in `stm32c0xx_hal.h`. That keeps the header light and avoids leaking HAL types into callers like `dispatcher.c`. Inside `uartTxTransmitText()`, the payload gets copied into a file-static `txBuff` before calling `HAL_UART_Transmit_IT()`, so the interrupt handler isn't reading straight out of the caller's buffer.

Even though CubeMX generated and linked `DMA1_Channel1` for `USART1_TX` inside `stm32c0xx_hal_msp.c` (and enabled `DMA1_Channel1_IRQn`), the firmware doesn't call `HAL_UART_Transmit_DMA()`. It uses interrupt-driven TX (`HAL_UART_Transmit_IT()`) instead. Similarly, `GPIO.c` includes `GPIO_InterruptEnable()` and `GPIO_InterruptDisable()`, and `main.c` sets up `PA6` as an output, none of which are used in the current loop.

Every pointer-taking helper (`delayInit`, `uartTxInit`, `uartTxTransmitText`, `dataProcProcessData`, `CCITT_16`) checks for `NULL` before dereferencing, and read-only buffer inputs are marked `const`.

## Things to keep in mind

Because `pirGetData()` bit-bangs `PB0` with 1 µs and 7 µs delays and doesn't mask interrupts around the loop, a `SysTick` or `USART1` interrupt firing mid-readout can stretch a bit window slightly. At a 15 ms dispatch period and 0.7 ms UART frame time, TX finishes long before the next `pirGetData()` call starts, so `USART1` isn't competing with the readout. If you add other interrupts or lower `dispatchDelay`, keep an eye on `PB0` with a logic analyzer.

`delayUs()` resets `TIM3`'s counter to `0` on every call, so `TIM3` effectively belongs to `delay.c` alone. Don't attach PWM channels or other time-sensitive duties to it without changing how delays are calculated.

`uartTxTransmitText()` doesn't check the `HAL_StatusTypeDef` returned by `HAL_UART_Transmit_IT()` or verify `len <= BUFFER_SIZE`. That's harmless with the fixed 8-byte frame sent every 15 ms, though if you pass longer buffers or trigger transmissions back-to-back, you'll want a bounds check and a busy check first.