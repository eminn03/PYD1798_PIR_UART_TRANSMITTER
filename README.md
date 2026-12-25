# PYD1798 PIR UART Transmitter

Bare-metal C firmware for the **STM32C071RBTx** (48 MHz HSI) that pulls 14-bit motion data from an **Excelitas PYD1798** digital PIR sensor over its single-wire **DIRECT LINK** interface, wraps the reading into an 8-byte binary frame with a CRC-16 checksum, and transmits it over UART every 15 ms.

Most of the repository is STM32CubeMX boilerplate. The actual firmware lives in seven small modules under `Core/Src/` and `Core/Inc/`.

## Architecture & Flow

On boot, `main.c` initializes the 48 MHz clock tree (`HSIDiv = 1`, `SYSCLK_DIV1`, `APB1_DIV1`) and the CubeMX peripherals (`GPIO`, `DMA`, `TIM3`, `USART1`), hands the handles to `delayInit()`, `pirInit()`, and `uartTxInit()`, and loops on `dispatchPirData()`.

`dispatcher.c` uses `HAL_GetTick()` to run the read-pack-transmit pipeline every 15 ms without blocking the main loop between intervals.

```mermaid
flowchart TD
    A([Boot / Reset]) --> B[SystemClock_Config<br/>48 MHz HSI]
    B --> C[Peripheral & Module Init<br/>TIM3 · USART1 · PB0]
    C --> D{HAL_GetTick - timer >= 15 ms?}
    D -- No --> D
    D -- Yes --> E[pirGetData on PB0<br/>Forced Readout over DIRECT LINK]
    E --> F[Clock out 28 bits MSB-first<br/>14-bit PIR + 14-bit Temp]
    F --> G[dataProcProcessData<br/>Pack 8-byte frame with pirValue]
    G --> H[CCITT_16 over bytes 0..4<br/>poly 0x1021, init 0x0000]
    H --> I[uartTxTransmitText<br/>Copy to txBuff -> HAL_UART_Transmit_IT]
    I --> D
```

## Sensor Readout (PYD1798 DIRECT LINK)

According to the [PYD 1798 / 7687 datasheet](https://www.excelitas.com/assets/product/document/pyd-1798-dual-element-digipyro-detector-datasheet.pdf?file=24747.pdf), the sensor integrates a 14-bit Sigma-Delta ADC for the dual pyroelectric elements and an internal temperature sensor, exposing both over a bidirectional one-wire interface called **DIRECT LINK**.

The datasheet specifies two readout modes: **Forced Readout** (host pulls the line high to start a transfer) and **Interrupt Readout** (sensor pulls the line high roughly every 16 ms if left idle past `tSMPL = 14.6 ms`). This firmware uses **Forced Readout** on **`PB0`**.

In `pirInit()`, the internal pull-up and pull-down bits for `PB0` are cleared (`GPIOB->PUPDR`), matching the datasheet requirement that pull resistors must not be used on the DIRECT LINK line. Microsecond timing comes from `TIM3` with `Prescaler = 47` at 48 MHz (1 µs per tick), and `GPIO.c` writes directly to `MODER`, `BSRR`, `BRR`, and `IDR` to avoid HAL overhead during direction changes.

Each call to `pirGetData()` runs this sequence:

1. Drive `PB0` high as an output for `120 µs`, then pull it low for `1 µs`.
2. Repeat 28 times (two 14-bit words, MSB first): drive low for `1 µs`, drive high for `1 µs`, switch to input, wait `7 µs`, and sample `IDR`.
3. Capture bits `[27:14]` into `data[0]` (`pirValue`) and bits `[13:0]` into `data[1]` (`tempValue`).
4. Drive `PB0` low as an output and release it back to input.

| Parameter | Datasheet Spec (PYD 1798) | Implementation (`pir.c` / `dispatcher.c`) |
| :--- | :--- | :--- |
| `tDS` (Forced start HIGH) | `110 – 200 µs` | `120 µs` |
| `tDL` (Bit clock LOW) | `200 – 2000 ns` | `1 µs` |
| `tDH` (Bit clock HIGH) | `200 – 2000 ns` | `1 µs` |
| `tBS` (Bit settling before sample) | `>= 2 µs` (`CLOAD < 10 pF`) | `7 µs` wait after switching to input |
| `tBIT` (Total bit period) | `<= 25 µs` | `9 µs` in delays + register overhead |
| Full readout window | `< 800 µs` recommended | `373 µs` in delays + loop overhead |
| `tUP` (Low hold after bit 0) | `> 1250 µs` | Immediate release (`delayUs(2000)` is commented out) |
| `tSMPL` (Max poll interval) | `14.6 ms` | `15 ms` (`dispatchDelay = 15`) |

Two small datasheet-to-code differences are worth noting: `pir.c` currently releases `PB0` immediately instead of holding it low for `tUP > 1250 µs`, and `dispatchDelay` is `15 ms`, just past `tSMPL` (`14.6 ms`). Both work fine in the current bench setup, though if you tighten polling or run into sensor-initiated interrupts, those are the first two numbers to revisit.

## Pinout & UART Packet Format

| Pin / Peripheral | Configuration | Role |
| :--- | :--- | :--- |
| `PB0` | GPIO (dynamic I/O) | PYD1798 DIRECT LINK data line (no internal pull) |
| `PB6` | `USART1_TX` (`AF0`) | 115200 baud, 8N1, no flow control, FIFO disabled |
| `PB7` | `USART1_RX` (`AF0`) | Configured by CubeMX, unused in app code |
| `PA6` | GPIO Output (PP) | Driven low at boot, currently unused |
| `TIM3` | `PSC = 47`, `ARR = 65535` | 1 MHz counter backing `delayUs()` |
| `DMA1_Channel1` | Linked to `USART1_TX` | Enabled in `stm32c0xx_hal_msp.c`, unused by `uartTx.c` |

`dataProcProcessData()` builds a fixed 8-byte big-endian frame (`dataDefinitions.h`):

| Byte | Constant | Value | Description |
| :---: | :--- | :--- | :--- |
| `0` | `DATA_IDX_STRT` | `0x02` | Start delimiter (`DATA_STRT`) |
| `1` | `DATA_IDX_LEN` | `0x08` | Total frame length (`DATA_LEN`) |
| `2` | `DATA_IDX_DEV_ADDR` | `0x10` | Device address (`DATA_DEV_ADDR`) |
| `3` | `DATA_IDX_PIR_MS` | `pirValue >> 8` | Upper byte of 14-bit PIR ADC count |
| `4` | `DATA_IDX_PIR_LS` | `pirValue & 0xFF` | Lower byte of 14-bit PIR ADC count |
| `5` | `DATA_IDX_CRC_MS` | `crc >> 8` | CRC-16/CCITT high byte |
| `6` | `DATA_IDX_CRC_LS` | `crc & 0xFF` | CRC-16/CCITT low byte |
| `7` | `DATA_IDX_END` | `0x03` | End delimiter (`DATA_END`) |

`CCITT_16()` in `crc.c` runs across bytes `0` to `4` (`DATA_LEN - 3`) with polynomial `0x1021` and seed `0x0000` (no reflection, no final XOR). At 115200 baud (8N1), an 8-byte frame takes roughly 0.7 ms to transmit.

## Project Structure

```text
PYD1798_PIR_UART_TRANSMITTER/
├── CMakeLists.txt                     # Build rules, user sources, .hex/.bin post-build
├── PIR_SENSOR_UART_TRANSMITTER.ioc    # STM32CubeMX hardware configuration
├── STM32C071xx_FLASH.ld               # Linker script for STM32C071xx
├── startup_stm32c071xx.s              # Cortex-M0+ startup assembly
├── cmake/
│   ├── gcc-arm-none-eabi.cmake        # GNU Arm Embedded toolchain file
│   ├── starm-clang.cmake              # ST Arm Clang toolchain file
│   └── stm32cubemx/CMakeLists.txt     # Generated HAL/CMSIS build targets
├── Core/
│   ├── Inc/
│   │   ├── dataDefinitions.h          # Frame constants, delimiters, byte indices
│   │   ├── dataProc.h                 # Frame builder API
│   │   ├── dispatcher.h               # 15 ms readout/TX scheduler API
│   │   ├── pir.h                      # PirData_t and PYD1798 API
│   │   ├── uartTx.h                   # UART wrapper (forward-declares handle)
│   │   ├── crc.h                      # CRC-16/CCITT API
│   │   ├── delay.h                    # Microsecond delay API
│   │   ├── GPIO.h                     # Register-level GPIO helpers
│   │   └── main.h, stm32c0xx_*.h      # CubeMX / HAL headers
│   └── Src/
│       ├── main.c                     # Boot, 48 MHz HSI init, main loop
│       ├── dispatcher.c               # 15 ms HAL_GetTick() trigger
│       ├── pir.c                      # DIRECT LINK single-wire readout
│       ├── dataProc.c                 # 8-byte packet assembly + CRC call
│       ├── uartTx.c                   # Local txBuff copy + HAL_UART_Transmit_IT
│       ├── crc.c                      # Bitwise CCITT-16 implementation
│       ├── delay.c                    # TIM3 busy-wait us delay
│       ├── GPIO.c                     # Direct MODER/BSRR/BRR/IDR access
│       └── stm32c0xx_*.c, sys*.c      # CubeMX MSP, IRQs, newlib & CMSIS stubs
└── Drivers/
    ├── CMSIS/                         # ARM Cortex-M0+ CMSIS headers
    └── STM32C0xx_HAL_Driver/          # ST HAL/LL peripheral drivers
```

## Building on Linux

Install `cmake` (3.22+), `make`, and the GNU Arm Embedded toolchain:

```bash
sudo apt install cmake make gcc-arm-none-eabi
```

Configure and build using the included toolchain file:

```bash
cmake -B build -DCMAKE_TOOLCHAIN_FILE=cmake/gcc-arm-none-eabi.cmake -DCMAKE_BUILD_TYPE=Debug
cmake --build build
```

Use `-DCMAKE_BUILD_TYPE=Release` for an `-Os` build. Alongside `PYD1798_PIR_UART_TRANSMITTER.elf`, a `POST_BUILD` step runs `arm-none-eabi-objcopy` to generate `PYD1798_PIR_UART_TRANSMITTER.hex` and `PYD1798_PIR_UART_TRANSMITTER.bin` inside `build/`. Compiler warnings are set to `-Wall -Wextra -Wshadow`.

## Code Notes

- `pirGetData()` already clocks out both `pirValue` and `tempValue`, though `dispatcher.c` only packs `.pirValue` into the UART frame right now.
- `uartTx.h` forward-declares `UART_HandleTypeDef` instead of including `stm32c0xx_hal.h`, keeping callers decoupled from HAL headers. `uartTxTransmitText()` copies the frame into a local static `txBuff` before calling `HAL_UART_Transmit_IT()`, and does not check the return status or `len <= BUFFER_SIZE`.
- `DMA1_Channel1` is wired to `USART1_TX` in CubeMX/MSP, and `GPIO_InterruptEnable()` / `GPIO_InterruptDisable()` exist in `GPIO.c`, but neither is used in the active code path.
- `delayUs()` resets `TIM3->CNT` to `0` on every call, so `TIM3` shouldn't be shared with other peripherals.
- `pirGetData()` doesn't mask interrupts around its `1 µs` / `7 µs` delays; at 15 ms spacing the 0.7 ms UART TX finishes long before the next read, so only `SysTick` can occasionally overlap.
- All pointer-taking public functions check for `NULL` and mark read-only inputs `const`.