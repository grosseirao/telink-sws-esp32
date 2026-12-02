// telink-sws-esp32 — gravador Telink SWS (Single Wire Slave) para TLSR825x com ESP32-S3.
//
// SPDX-License-Identifier: MIT
// Copyright (c) 2026 grosseirao
// Protocolo e temporização baseados no telinkdebugger de David Given
// (https://github.com/davidgiven/telinkdebugger, MIT, Copyright (c) 2024 David Given),
// adaptados para o TLSR825x (endereços de 24 bits) e reescritos em bit-bang para o ESP32.
//
// Ligação:  ESP32 GPIO_SWS -> pino SWS do alvo (direto, sem resistor)
//           ESP32 GPIO_RST -> pino RST do alvo
//           GND comum; alvo alimentado pelo 3V3 do ESP32 (nunca 5V).
//
// Protocolo texto pela serial (2 Mbaud; valores em hex; respostas terminam em S ou E;
// linhas começando com # são comentários):
//   i                 reset + parada da CPU; responde "# socid=XXXX" e S/E
//   s                 lê o SOC ID (registrador 0x7e)
//   Raaaaaannnn       lê nnnn bytes de memória/registradores a partir de aaaaaa
//   Waaaaaannnn<hex>  escreve nnnn bytes a partir de aaaaaa
//   Aaaaaaannnn       lê nnnn bytes da FLASH (modo automático do SPI, ~16 KB/s)
//   Faaaaaannnn       lê nnnn bytes da FLASH byte a byte (lento, ~1,5 KB/s)
//   J                 lê o JEDEC ID da flash
//   r0 / r1           RST em nível baixo / alto
//   g                 pulso de reset e deixa o alvo rodar
//   tNN               unidade de tempo do SWS em décimos de µs, em hex (padrão 08 = 0,8 µs)
//   d                 diagnóstico: tempos brutos de uma leitura do 0x7e
//   c                 diagnóstico: captura das bordas da linha SWS após um pedido de leitura
//   p                 diagnóstico: nível atual dos pinos SWS e RST
//   x                 diagnóstico: força SWS e RST para baixo e mede a volta (fio solto? curto?)
//   z                 diagnóstico: varre os GPIOs livres com pull-up/pull-down (onde estão os fios?)

#include <Arduino.h>
#include "hal/gpio_ll.h"
#include "soc/gpio_struct.h"
#include "esp_cpu.h"

#define GPIO_SWS 4
#define GPIO_RST 5

static uint32_t cpu_mhz;
static uint32_t unit_cyc;          // um "quinto" de bit SWS, em ciclos de CPU
static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;

static inline uint32_t cyc() { return esp_cpu_get_cycle_count(); }
static inline void wait_cyc(uint32_t start, uint32_t n) { while (cyc() - start < n) {} }
static inline void sws_lo() { gpio_ll_set_level(&GPIO, (gpio_num_t)GPIO_SWS, 0); }
static inline void sws_hi() { gpio_ll_set_level(&GPIO, (gpio_num_t)GPIO_SWS, 1); }
static inline int sws_in() { return gpio_ll_get_level(&GPIO, (gpio_num_t)GPIO_SWS); }
static inline void sws_drive() { gpio_ll_output_enable(&GPIO, (gpio_num_t)GPIO_SWS); }
static inline void sws_release() { gpio_ll_output_disable(&GPIO, (gpio_num_t)GPIO_SWS); }

// ---------------- nível de bit ----------------

// Um bit SWS = 5 unidades. 1: 4 baixo + 1 alto. 0: 1 baixo + 4 alto.
static inline void IRAM_ATTR tx_bit(int b) {
  uint32_t t = cyc();
  sws_lo();
  wait_cyc(t, (b ? 4 : 1) * unit_cyc);
  sws_hi();
  wait_cyc(t, 5 * unit_cyc);
}

// 9 bits (flag + 8 dados, MSB primeiro) + bit de término 0.
static void IRAM_ATTR tx_nine(uint16_t v) {
  sws_hi();
  sws_drive();
  for (int i = 8; i >= 0; i--) tx_bit((v >> i) & 1);
  tx_bit(0);
  sws_release();
}

static void tx_cmd(uint8_t b)  { portENTER_CRITICAL(&mux); tx_nine(0x100 | b); portEXIT_CRITICAL(&mux); }
static void tx_data(uint8_t b) { portENTER_CRITICAL(&mux); tx_nine(b); portEXIT_CRITICAL(&mux); }

static uint32_t diag_low[8], diag_high[8];
static bool rx_timeout;

// Lê um byte: pulso baixo de disparo, depois o alvo envia 8 bits.
static uint8_t IRAM_ATTR rx_byte_raw() {
  const uint32_t to = 400 * cpu_mhz;          // 400 µs de timeout por borda
  uint8_t v = 0;
  rx_timeout = false;
  uint32_t t = cyc();
  sws_lo(); sws_drive();
  wait_cyc(t, 5 * unit_cyc);                  // disparo ~ 1 bit em nível baixo
  sws_hi();
  t = cyc(); wait_cyc(t, cpu_mhz / 10);       // 0,1 µs alto ativo para subir rápido
  sws_release();
  t = cyc();
  while (!sws_in()) if (cyc() - t > to) { rx_timeout = true; return 0; }

  bool already_low = false;
  for (int i = 0; i < 8; i++) {
    if (!already_low) {
      t = cyc();
      while (sws_in()) if (cyc() - t > to) { rx_timeout = true; return v; }
    }
    already_low = false;
    uint32_t t0 = cyc();
    while (!sws_in()) if (cyc() - t0 > to) { rx_timeout = true; return v; }
    uint32_t low = cyc() - t0;
    uint32_t t1 = cyc();
    bool one = false;
    while (cyc() - t1 < low) {
      if (!sws_in()) { one = true; already_low = true; break; }
    }
    diag_low[i] = low;
    diag_high[i] = cyc() - t1;
    v = (v << 1) | (one ? 1 : 0);
  }
  // espera a linha ficar alta e estável (~3 bits)
  t = cyc();
  while (cyc() - t < 15 * unit_cyc) { if (!sws_in()) t = cyc(); }
  return v;
}

static uint8_t rx_byte() {
  portENTER_CRITICAL(&mux);
  uint8_t v = rx_byte_raw();
  portEXIT_CRITICAL(&mux);
  return v;
}

// ---------------- nível de transação (endereço de 24 bits) ----------------

static void hdr(uint32_t addr, uint8_t rw) {
  tx_cmd(0x5a);
  tx_data((addr >> 16) & 0xff);
  tx_data((addr >> 8) & 0xff);
  tx_data(addr & 0xff);
  tx_data(rw);
}
static void end_cmd() { tx_cmd(0xff); }

static void wr_bytes(uint32_t addr, const uint8_t *d, uint32_t n) {
  hdr(addr, 0x00);
  for (uint32_t i = 0; i < n; i++) tx_data(d[i]);
  end_cmd();
}
static void wr8(uint32_t addr, uint8_t v) { wr_bytes(addr, &v, 1); }

static bool rd_bytes(uint32_t addr, uint8_t *d, uint32_t n) {
  hdr(addr, 0x80);
  bool ok = true;
  for (uint32_t i = 0; i < n; i++) { d[i] = rx_byte(); if (rx_timeout) ok = false; }
  end_cmd();
  return ok;
}
static bool rd8(uint32_t addr, uint8_t *v) { return rd_bytes(addr, v, 1); }

// ---------------- alvo ----------------

static uint16_t socid() {
  uint8_t b[2] = {0, 0};
  rd_bytes(0x00007e, b, 2);
  return b[0] | (b[1] << 8);
}

static void halt_spam(uint32_t ms) {
  uint32_t t = millis();
  while (millis() - t < ms) wr8(0x000602, 0x05);
}

static bool init_target() {
  digitalWrite(GPIO_RST, LOW);
  halt_spam(20);
  digitalWrite(GPIO_RST, HIGH);
  halt_spam(30);                       // para a CPU logo após sair do reset
  delay(20);                           // deixa o clock do alvo estabilizar
  halt_spam(5);
  wr8(0x0000b3, 0x00);                 // SWS em modo RAM (auto-incremento)
  wr8(0x0000b2, 0x0c);                 // velocidade do SWS do alvo: testado sem erros de 0x08 a 0x20
                                       // (o padrão 0x05 gera pulsos de 0,2 µs e perde bits "1")
  uint8_t z[4] = {0, 0, 0, 0};
  wr_bytes(0x000620, z, 4);            // desliga timers/watchdog
  uint16_t id = 0;
  for (int k = 0; k < 8; k++) {
    id = socid();
    if (id == 0x5562) break;
    delay(5);
    halt_spam(2);
  }
  Serial.printf("# socid=%04x\n", id);
  return id == 0x5562;
}

// Flash pelo controlador SPI do alvo: 0x0c = dado, 0x0d = controle (bit0 = CS).
static bool flash_begin_read(uint32_t addr) {
  wr8(0x00000d, 0x00);                 // CS baixo
  wr8(0x00000c, 0x03);                 // READ
  wr8(0x00000c, (addr >> 16) & 0xff);
  wr8(0x00000c, (addr >> 8) & 0xff);
  wr8(0x00000c, addr & 0xff);
  wr8(0x0000b3, 0x80);                 // SWS em modo FIFO (sem auto-incremento)
  return true;
}
static void flash_end() {
  wr8(0x0000b3, 0x00);
  wr8(0x00000d, 0x01);                 // CS alto
}

// Leitura rápida: modo automático do SPI do alvo (como flash_read_page do SDK Telink).
// Com 0x0d = 0x0a, cada leitura de 0x0c devolve um byte e já dispara o próximo;
// com o SWS em modo FIFO, uma única transação lê n bytes seguidos.
static bool flash_read_auto(uint32_t addr, uint8_t *d, uint32_t n) {
  wr8(0x00000d, 0x01);                 // CS alto (reinicia)
  wr8(0x00000d, 0x00);                 // CS baixo
  wr8(0x00000c, 0x03);                 // READ
  wr8(0x00000c, (addr >> 16) & 0xff);
  wr8(0x00000c, (addr >> 8) & 0xff);
  wr8(0x00000c, addr & 0xff);
  wr8(0x00000c, 0x00);                 // clocks do primeiro byte
  wr8(0x00000d, 0x0a);                 // modo automático de leitura (RD | SDO), CS baixo
  wr8(0x0000b3, 0x80);                 // SWS em modo FIFO
  hdr(0x00000c, 0x80);
  bool ok = true;
  for (uint32_t i = 0; i < n; i++) {
    d[i] = rx_byte();
    if (rx_timeout) { ok = false; break; }   // o fluxo avançou: o PC relê o bloco todo
  }
  end_cmd();
  wr8(0x0000b3, 0x00);
  wr8(0x00000d, 0x01);                 // sai do modo automático, CS alto
  return ok;
}

// ---------------- entrada de comandos ----------------

static int getc_blocking() { while (!Serial.available()) delay(0); return Serial.read(); }
static uint32_t read_hex(int digits) {
  uint32_t v = 0;
  for (int i = 0; i < digits; i++) {
    int c = getc_blocking();
    v <<= 4;
    if (c >= '0' && c <= '9') v |= c - '0';
    else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
    else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
  }
  return v;
}

static uint8_t buf[4096];

void setup() {
  Serial.begin(2000000);
  cpu_mhz = getCpuFrequencyMhz();
  unit_cyc = cpu_mhz * 8 / 10;         // 0,8 µs (bit de 4 µs), testado com TLSR8258
  pinMode(GPIO_RST, OUTPUT);
  digitalWrite(GPIO_RST, LOW);         // alvo em reset até o comando i
  pinMode(GPIO_SWS, INPUT_PULLUP);
  gpio_ll_set_level(&GPIO, (gpio_num_t)GPIO_SWS, 1);
  delay(500);
  Serial.printf("# telink-sws-esp32 pronto, cpu %lu MHz, SWS=GPIO%d RST=GPIO%d\n", cpu_mhz, GPIO_SWS, GPIO_RST);
}

void loop() {
  if (!Serial.available()) { delay(1); return; }
  int c = Serial.read();
  switch (c) {
    case 'i': Serial.println(init_target() ? "S" : "E"); break;
    case 's': Serial.printf("# socid=%04x\nS\n", socid()); break;
    case 'r': { int v = getc_blocking() == '1'; digitalWrite(GPIO_RST, v); Serial.println("S"); break; }
    case 'g': digitalWrite(GPIO_RST, LOW); delay(5); digitalWrite(GPIO_RST, HIGH); Serial.println("S"); break;
    case 't': { uint32_t v = read_hex(2); if (v) unit_cyc = cpu_mhz * v / 10; Serial.printf("# unit=%lu ciclos\nS\n", unit_cyc); break; }
    case 'R': {
      uint32_t a = read_hex(6), n = read_hex(4);
      if (n > sizeof(buf)) n = sizeof(buf);
      bool ok = rd_bytes(a, buf, n);
      for (uint32_t i = 0; i < n; i++) Serial.printf("%02x", buf[i]);
      Serial.println();
      Serial.println(ok ? "S" : "E");
      break;
    }
    case 'W': {
      uint32_t a = read_hex(6), n = read_hex(4);
      if (n > sizeof(buf)) n = sizeof(buf);
      for (uint32_t i = 0; i < n; i++) buf[i] = read_hex(2);
      wr_bytes(a, buf, n);
      Serial.println("S");
      break;
    }
    case 'F': {
      uint32_t a = read_hex(6), n = read_hex(4);
      if (n > sizeof(buf)) n = sizeof(buf);
      bool ok = true;
      flash_begin_read(a);
      for (uint32_t i = 0; i < n; i++) {
        wr8(0x00000c, 0xff);           // gera 8 clocks no SPI
        // o 0x0c guarda o último byte recebido: reler não avança a flash
        bool got = false;
        for (int k = 0; k < 6 && !got; k++) got = rd8(0x00000c, &buf[i]);
        if (!got) ok = false;
      }
      flash_end();
      for (uint32_t i = 0; i < n; i++) Serial.printf("%02x", buf[i]);
      Serial.println();
      Serial.println(ok ? "S" : "E");
      break;
    }
    case 'A': {
      uint32_t a = read_hex(6), n = read_hex(4);
      if (n > sizeof(buf)) n = sizeof(buf);
      bool ok = flash_read_auto(a, buf, n);
      for (uint32_t i = 0; i < n; i++) Serial.printf("%02x", buf[i]);
      Serial.println();
      Serial.println(ok ? "S" : "E");
      break;
    }
    case 'J': {
      uint8_t id[3];
      bool ok = true;
      wr8(0x00000d, 0x00);
      wr8(0x00000c, 0x9f);
      wr8(0x0000b3, 0x80);
      for (int i = 0; i < 3; i++) { wr8(0x00000c, 0xff); if (!rd8(0x00000c, &id[i])) ok = false; }
      flash_end();
      Serial.printf("%02x%02x%02x\n%s\n", id[0], id[1], id[2], ok ? "S" : "E");
      break;
    }
    case 'd': {
      hdr(0x00007e, 0x80);
      uint8_t v = rx_byte();
      end_cmd();
      Serial.printf("# byte=%02x timeout=%d unit=%lu\n", v, rx_timeout, unit_cyc);
      for (int i = 0; i < 8; i++) Serial.printf("# bit%d baixo=%lu alto=%lu\n", 7 - i, diag_low[i], diag_high[i]);
      Serial.println("S");
      break;
    }
    case 'c': {
      // captura: cabeçalho de leitura do 0x7e, pulso de disparo e registro das bordas por 300 µs
      static uint32_t edges[128];
      int ne = 0;
      int lvl_idle = sws_in();
      hdr(0x00007e, 0x80);
      portENTER_CRITICAL(&mux);
      uint32_t t = cyc();
      sws_lo(); sws_drive();
      wait_cyc(t, 5 * unit_cyc);
      sws_hi();
      uint32_t t2 = cyc(); wait_cyc(t2, cpu_mhz / 10);
      sws_release();
      uint32_t t0 = cyc();
      int last = sws_in();
      while (cyc() - t0 < 300 * cpu_mhz && ne < 128) {
        int v = sws_in();
        if (v != last) { edges[ne++] = ((cyc() - t0) << 1) | v; last = v; }
      }
      int lvl_end = sws_in();
      portEXIT_CRITICAL(&mux);
      end_cmd();
      Serial.printf("# idle=%d fim=%d bordas=%d (tempo em ns, nível após a borda)\n", lvl_idle, lvl_end, ne);
      for (int i = 0; i < ne; i++)
        Serial.printf("# %6lu ns -> %lu\n", (edges[i] >> 1) * 1000 / cpu_mhz, edges[i] & 1);
      Serial.println("S");
      break;
    }
    case 'p': Serial.printf("# SWS=%d RST=%d\nS\n", sws_in(), digitalRead(GPIO_RST)); break;
    case 'x': {
      // teste de força: puxa SWS e RST para baixo por 200 µs e lê de volta
      for (int g : {GPIO_SWS, GPIO_RST}) {
        pinMode(g, INPUT);
        delay(2);
        int antes = digitalRead(g);
        uint32_t t = micros();
        pinMode(g, OUTPUT); digitalWrite(g, LOW);
        delayMicroseconds(200);
        int durante = gpio_ll_get_level(&GPIO, (gpio_num_t)g);
        pinMode(g, INPUT);
        delayMicroseconds(2);
        int depois2us = digitalRead(g);
        delay(2);
        int depois = digitalRead(g);
        Serial.printf("# GPIO%d antes=%d forçado_baixo_lê=%d depois_2us=%d depois_2ms=%d%s\n", g, antes, durante, depois2us, depois,
                      durante ? "  <-- NÃO desce: ligado direto em 3V3?" : "");
        (void)t;
      }
      pinMode(GPIO_RST, OUTPUT); digitalWrite(GPIO_RST, HIGH);
      pinMode(GPIO_SWS, INPUT_PULLUP);
      Serial.println("S");
      break;
    }
    case 'z': {
      // varredura: cada GPIO livre com pull-down; nível 1 = ligado a algo com pull-up/tensão
      static const int gp[] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,21,38,39,40,41,42,47,48};
      pinMode(GPIO_RST, INPUT);                       // solta o RST durante a varredura
      for (int g : gp) {
        pinMode(g, INPUT_PULLDOWN);
        delay(2);
        int v = digitalRead(g);
        pinMode(g, INPUT_PULLUP);
        delay(2);
        int u = digitalRead(g);
        Serial.printf("# GPIO%-2d pulldown=%d pullup=%d%s\n", g, v, u, v ? "  <-- ligado em nível alto" : (!u ? "  <-- preso em nível baixo" : ""));
      }
      pinMode(GPIO_RST, OUTPUT); digitalWrite(GPIO_RST, HIGH);
      pinMode(GPIO_SWS, INPUT_PULLUP);
      Serial.println("S");
      break;
    }
    case '\r': case '\n': case ' ': break;
    default: Serial.println("?"); break;
  }
}
