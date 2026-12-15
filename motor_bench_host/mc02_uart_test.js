// Exercise the real MC02 USART1 configuration, link selection and bsp_usart callback,
// without UART hardware.
import { execFileSync } from 'node:child_process';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const root = fileURLToPath(new URL('../motorbench-mc02/', import.meta.url));
const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'mb-mc02-uart-'));
const env = { ...process.env };
if (process.platform === 'win32') env.PATH = `C:/msys64/mingw64/bin;${env.PATH}`;
try {
  /* 1. Compile the real CubeMX usart.c against actual H723 HAL headers. */
  const usartTest = path.join(tmp, 'usart_test.c');
  const usartExe = path.join(tmp, 'usart_test');
  fs.writeFileSync(usartTest, `
#include <assert.h>
#include <string.h>
#include "usart.h"
static UART_HandleTypeDef *initialized;
static unsigned tx_thresh, rx_thresh, fifo_disabled;
HAL_StatusTypeDef HAL_UART_Init(UART_HandleTypeDef *h) { initialized = h; return HAL_OK; }
HAL_StatusTypeDef HAL_UARTEx_SetTxFifoThreshold(UART_HandleTypeDef *h, uint32_t threshold) {
    assert(h == &huart1 && threshold == UART_TXFIFO_THRESHOLD_1_8); tx_thresh++; return HAL_OK;
}
HAL_StatusTypeDef HAL_UARTEx_SetRxFifoThreshold(UART_HandleTypeDef *h, uint32_t threshold) {
    assert(h == &huart1 && threshold == UART_RXFIFO_THRESHOLD_1_8); rx_thresh++; return HAL_OK;
}
HAL_StatusTypeDef HAL_UARTEx_DisableFifoMode(UART_HandleTypeDef *h) { assert(h == &huart1); fifo_disabled++; return HAL_OK; }
void Error_Handler(void) { assert(0); }
int main(void) {
    MX_USART1_UART_Init();
    assert(initialized == &huart1 && huart1.Instance == USART1);
    assert(huart1.Init.WordLength == UART_WORDLENGTH_8B);
    assert(huart1.Init.StopBits == UART_STOPBITS_1);
    assert(huart1.Init.Parity == UART_PARITY_NONE);
    assert(huart1.Init.Mode == UART_MODE_TX_RX);
    assert(huart1.Init.HwFlowCtl == UART_HWCONTROL_NONE);
    assert(huart1.Init.OverSampling == UART_OVERSAMPLING_16);
    assert(tx_thresh == 1 && rx_thresh == 1 && fifo_disabled == 1);
    return 0;
}
`);
  const usartIncludes = ['Core/Inc', 'Drivers/STM32H7xx_HAL_Driver/Inc',
    'Drivers/CMSIS/Device/ST/STM32H7xx/Include', 'Drivers/CMSIS/Include']
    .flatMap(p => ['-I', path.join(root, p)]);
  execFileSync('gcc', ['-std=gnu11', '-DSTM32H723xx', '-DUSE_HAL_DRIVER', '-O1', '-w',
    '-ffunction-sections', '-fdata-sections', ...usartIncludes,
    usartTest, path.join(root, 'Core/Src/usart.c'), '-Wl,--gc-sections', '-o', usartExe],
  { env, stdio: 'pipe' });
  execFileSync(usartExe, [], { env, stdio: 'pipe', timeout: 5000 });

  const usartSource = fs.readFileSync(path.join(root, 'Core/Src/usart.c'), 'utf8');
  for (const fragment of [
    'PA9     ------> USART1_TX', 'PA10     ------> USART1_RX',
    'GPIO_AF7_USART1', 'DMA_REQUEST_USART1_TX', 'DMA_REQUEST_USART1_RX',
    '__HAL_LINKDMA(uartHandle,hdmatx,hdma_usart1_tx)',
    '__HAL_LINKDMA(uartHandle,hdmarx,hdma_usart1_rx)',
    'USART1_IRQHandler',
  ]) {
    if (fragment === 'USART1_IRQHandler') continue; // checked in stm32h7xx_it.c below
    if (!usartSource.includes(fragment)) throw new Error(`USART1 MSP missing: ${fragment}`);
  }
  const itSource = fs.readFileSync(path.join(root, 'Core/Src/stm32h7xx_it.c'), 'utf8');
  if (!/USART1_IRQHandler[\s\S]*?HAL_UART_IRQHandler\(&huart1\)/.test(itSource)
      || !/DMA2_Stream2_IRQHandler[\s\S]*?HAL_DMA_IRQHandler\(&hdma_usart1_tx\)/.test(itSource)
      || !/DMA2_Stream3_IRQHandler[\s\S]*?HAL_DMA_IRQHandler\(&hdma_usart1_rx\)/.test(itSource)) {
    throw new Error('USART1 TX/RX IRQ handlers are not wired');
  }

  /* 2. Compile the real link-selection block from motor_bench_app.c for USB (default) and UART. */
  const appSource = fs.readFileSync(path.join(root, 'application/motor_bench_app/motor_bench_app.c'), 'utf8');
  const block = appSource.match(/#if defined\(MOTOR_BENCH_LINK_USB\)[\s\S]*?#else[\s\S]*?#endif/)?.[0];
  if (!block) throw new Error('MC02 app link selection block not found');
  const linkTest = path.join(tmp, 'link_test.c');
  fs.writeFileSync(linkTest, `
#include <assert.h>
#include <stdint.h>
#include "robot_def.h"
#ifdef TEST_UART
#undef MOTOR_BENCH_LINK_USB
#define MOTOR_BENCH_LINK_UART
#endif
typedef int HAL_StatusTypeDef;
#define HAL_OK 0
typedef struct { struct { uint32_t BaudRate; } Init; } UART_HandleTypeDef;
static UART_HandleTypeDef huart1;
static int usb_calls, uart_calls, hal_init_calls;
static void *uart_handle;
static void MotorBenchInitUSB(void) { usb_calls++; }
static void MotorBenchInit(void *h) { uart_calls++; uart_handle = h; }
static HAL_StatusTypeDef HAL_UART_Init(UART_HandleTypeDef *h) { assert(h == &huart1); hal_init_calls++; return HAL_OK; }
static void Error_Handler(void) { assert(0); }
int main(void) {
${block}
#ifdef TEST_UART
    assert(huart1.Init.BaudRate == 115200U);
    assert(hal_init_calls == 1 && uart_calls == 1 && uart_handle == &huart1 && usb_calls == 0);
#else
    assert(usb_calls == 1 && uart_calls == 0 && hal_init_calls == 0);
#endif
    return 0;
}
`);
  const linkIncludes = ['-I', path.join(root, 'application')];
  for (const [name, flags] of [['usb', []], ['uart', ['-DTEST_UART']]]) {
    const exe = path.join(tmp, `link_${name}`);
    execFileSync('gcc', ['-std=gnu11', ...flags, ...linkIncludes, linkTest, '-o', exe], { env, stdio: 'pipe' });
    execFileSync(exe, [], { env, stdio: 'pipe', timeout: 5000 });
  }
  const robotDef = fs.readFileSync(path.join(root, 'application/robot_def.h'), 'utf8');
  if (!/^#define MOTOR_BENCH_LINK_USB$/m.test(robotDef)
      || /^#define MOTOR_BENCH_LINK_UART$/m.test(robotDef)
      || !/^#define MOTOR_BENCH_UART_BAUD_RATE 115200U$/m.test(robotDef)) {
    throw new Error('MC02 default link must be USB CDC with optional USART1 at 115200');
  }

  /* 3. Compile the real bsp_usart.c with HAL stubs: recv_len, clear-by-Size, rearm, TX modes. */
  const stubDir = path.join(tmp, 'stub');
  fs.mkdirSync(stubDir);
  fs.writeFileSync(path.join(stubDir, 'main.h'), `#pragma once
#include <stdint.h>
typedef int HAL_StatusTypeDef;
#define HAL_OK 0
#define HAL_UART_STATE_BUSY_TX 1
#define DMA_IT_HT 1
#define __HAL_DMA_DISABLE_IT(h, it) ((void)(h), (void)(it))
typedef struct { int gState; void *hdmarx; } UART_HandleTypeDef;
typedef struct { int dummy; } DMA_HandleTypeDef;
HAL_StatusTypeDef HAL_UARTEx_ReceiveToIdle_DMA(UART_HandleTypeDef *h, uint8_t *buf, uint16_t size);
HAL_StatusTypeDef HAL_UART_Transmit(UART_HandleTypeDef *h, uint8_t *buf, uint16_t size, uint32_t timeout);
HAL_StatusTypeDef HAL_UART_Transmit_IT(UART_HandleTypeDef *h, uint8_t *buf, uint16_t size);
HAL_StatusTypeDef HAL_UART_Transmit_DMA(UART_HandleTypeDef *h, uint8_t *buf, uint16_t size);
void HAL_UARTEx_RxEventCallback(UART_HandleTypeDef *huart, uint16_t Size);
void HAL_UART_ErrorCallback(UART_HandleTypeDef *huart);
`);
  const bspTest = path.join(tmp, 'bsp_test.c');
  fs.writeFileSync(bspTest, `
#include <assert.h>
#include <string.h>
#include "bsp_usart.h"
static UART_HandleTypeDef uart;
static unsigned rearm, blocking, it, dma, cb_calls, cb_len;
static uint8_t sent[64];
static unsigned sent_len;
static uint8_t *rearm_buf;
static uint16_t rearm_size;
static USARTInstance *registered;
HAL_StatusTypeDef HAL_UARTEx_ReceiveToIdle_DMA(UART_HandleTypeDef *h, uint8_t *buf, uint16_t size) {
    assert(h == &uart); rearm++; rearm_buf = buf; rearm_size = size; return HAL_OK;
}
HAL_StatusTypeDef HAL_UART_Transmit(UART_HandleTypeDef *h, uint8_t *buf, uint16_t size, uint32_t timeout) {
    (void)h; (void)timeout; blocking++; memcpy(sent, buf, size); sent_len = size; return HAL_OK;
}
HAL_StatusTypeDef HAL_UART_Transmit_IT(UART_HandleTypeDef *h, uint8_t *buf, uint16_t size) {
    (void)h; it++; memcpy(sent, buf, size); sent_len = size; return HAL_OK;
}
HAL_StatusTypeDef HAL_UART_Transmit_DMA(UART_HandleTypeDef *h, uint8_t *buf, uint16_t size) {
    (void)h; dma++; memcpy(sent, buf, size); sent_len = size; return HAL_OK;
}
static void module_cb(void) { cb_calls++; cb_len = registered->recv_len; }
int main(void) {
    USART_Init_Config_s config = { .recv_buff_size = 32, .usart_handle = &uart, .module_callback = module_cb };
    USARTInstance *instance = USARTRegister(&config);
    assert(instance != 0 && rearm == 1 && rearm_buf == instance->recv_buff && rearm_size == 32);
    registered = instance;
    uint8_t payload[8] = {1,2,3,4,5,6,7,8};
    USARTSend(instance, payload, 8, USART_TRANSFER_BLOCKING); assert(blocking == 1 && sent_len == 8 && !memcmp(sent, payload, 8));
    USARTSend(instance, payload, 8, USART_TRANSFER_IT); assert(it == 1);
    USARTSend(instance, payload, 8, USART_TRANSFER_DMA); assert(dma == 1 && sent_len == 8 && !memcmp(sent, payload, 8));
    for (unsigned i = 0; i < 32; i++) instance->recv_buff[i] = (uint8_t)(i + 1);
    HAL_UARTEx_RxEventCallback(&uart, 17);
    assert(cb_calls == 1 && cb_len == 17 && instance->recv_len == 0);
    assert(rearm == 2 && rearm_buf == instance->recv_buff && rearm_size == 32);
    for (unsigned i = 0; i < 17; i++) assert(instance->recv_buff[i] == 0);
    for (unsigned i = 17; i < 32; i++) assert(instance->recv_buff[i] == (uint8_t)(i + 1));
    HAL_UART_ErrorCallback(&uart);
    assert(rearm == 3 && instance->recv_len == 0);
    return 0;
}
`);
  const bspExe = path.join(tmp, 'bsp_test');
  const bspDir = path.join(root, 'bsp/usart');
  execFileSync('gcc', ['-std=gnu11', '-I', stubDir, '-I', bspDir,
    bspTest, path.join(bspDir, 'bsp_usart.c'), '-o', bspExe], { env, stdio: 'pipe' });
  execFileSync(bspExe, [], { env, stdio: 'pipe', timeout: 5000 });

  console.log('PASS MC02 USART1: real usart.c 8-N-1 + PA9/PA10 + TX/RX DMA/IRQ, default USB link, optional UART at 115200 8-N-1, bsp recv_len/clear/rearm');
} finally {
  fs.rmSync(tmp, { recursive: true, force: true });
}
