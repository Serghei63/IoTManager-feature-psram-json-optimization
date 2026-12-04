/*
#pragma once

// В папке toolchchain с которым собирались 
// (Для esp32 например %%USERPROFILE%/.platformio/packages/toolchain-xtensa-esp32@8.4.0+2021r2-patch5/bin)
// из командной строки Windows (cmd) запустить файл c параметрами:
// xtensa-esp32-elf-addr2line.exe -pfiaC -e Путь_к_файлу/firmware.elf Стэк_адресов_из_сообщения
// %%USERPROFILE%/.platformio/packages/toolchain-xtensa-esp32@8.4.0+2021r2-patch5/bin xtensa-esp32-elf-addr2line.exe -pfiaC -e .pio/build/esp32_4mb3f/firmware.elf Стэк_адресов
#include "Global.h"
#if defined(ESP32) && !defined(esp32c3m_4mb) && !defined(esp32c6_4mb) && !defined(esp32c6_8mb)
#define RESTART_DEBUG_INFO
#endif
#if defined(RESTART_DEBUG_INFO)
#define CONFIG_RESTART_DEBUG_STACK_DEPTH 15
typedef struct {
  size_t heap_total;
  size_t heap_free;
  size_t heap_free_min;
  time_t heap_min_time;
  uint32_t backtrace[CONFIG_RESTART_DEBUG_STACK_DEPTH];
} re_restart_debug_t;
__NOINIT_ATTR static int8_t bootloop_panic_count;

void IRAM_ATTR debugUpdate();
#endif // RESTART_DEBUG_INFO



extern "C" void __real_esp_panic_handler(void*);
void printDebugTrace();
void sendDebugTraceAndFreeMemory(bool);

void startWatchDog();
//extern "C" bool verifyRollbackLater();
void verifyFirmware();
*/
#pragma once

#include "Global.h"

#if defined(ESP32) && !defined(esp32c3m_4mb) && !defined(esp32c6_4mb) && !defined(esp32c6_8mb)
#ifndef RESTART_DEBUG_INFO
#define RESTART_DEBUG_INFO
#endif
#endif

#if defined(RESTART_DEBUG_INFO)
#define CONFIG_RESTART_DEBUG_STACK_DEPTH 15

typedef struct {
  size_t heap_total;
  size_t heap_free;
  size_t heap_free_min;
  time_t heap_min_time;
  uint32_t backtrace[CONFIG_RESTART_DEBUG_STACK_DEPTH];
} re_restart_debug_t;

extern __NOINIT_ATTR int8_t bootloop_panic_count;

void IRAM_ATTR debugUpdate();
re_restart_debug_t debugGet(bool clearAfterRead = true);
#endif // RESTART_DEBUG_INFO

// Защита для IntelliSense в VS Code и безопасная слабая ссылка для линковщика
#ifdef __INTELLISENSE__
void __real_esp_panic_handler(void*);
#else
extern "C" void __real_esp_panic_handler(void*) __attribute__((weak));
#endif

void printDebugTrace();
void sendDebugTraceAndFreeMemory(bool postMsg);

void startWatchDog();
void verifyFirmware();


// Исправлено: bootloop_panic_count сделана extern (единая переменная на весь проект), обновлен прототип debugGet.