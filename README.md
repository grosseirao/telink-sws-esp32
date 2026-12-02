# telink-sws-esp32

Gravador **Telink SWS** (Single Wire Slave) para chips **TLSR825x** (TLSR8251, TLSR8253, TLSR8258), feito com um **ESP32-S3**. Lê a flash inteira do chip alvo usando só 4 fios, sem resistor e sem carregar nenhum programa no alvo.

Os TLSR825x estão em muitos aparelhos Zigbee e BLE baratos, como módulos Tuya (ZTU, ZT3L, ZT2S), sensores e interruptores. Este gravador serve para fazer **backup do firmware original** antes de trocar por um firmware próprio.

![Ligação](docs/ligacao.svg)

## O que funciona

| Função | Estado |
|---|---|
| Conectar, parar a CPU e ler o SOC ID (`0x5562`) | ✔ |
| Ler o JEDEC ID da flash | ✔ |
| Ler a flash inteira: modo rápido (~16 KB/s, 1 MB em ~1 min) e modo lento (~1,5 KB/s) | ✔ |
| Ler e escrever RAM e registradores | ✔ |
| Gravar e apagar a flash | ainda não |

Testado com:
- **Alvo:** módulo Tuya ZTU (TLSR8258, flash GigaDevice GD25Q80 de 1 MB).
- **Gravador:** placa ESP32-S3 DevKitC-1 (clone N16R8, porta COM com CH343).
- **Resultado:** o dump de 1 MB saiu com o mesmo SHA-256 em três leituras completas, duas no modo lento e uma no rápido.

## Por que não um adaptador USB-serial?

O método mais conhecido é o [TlsrComProg825x](https://github.com/pvvx/TlsrComProg825x) do pvvx, que **simula** o SWS com a UART de um adaptador USB-serial e um resistor. Ele funciona com adaptadores CH340 e similares, mas **não com chips FTDI**: o FTDI filtra os caracteres UART "inválidos" que a simulação usa ([pvvx/TLSRPGM#2](https://github.com/pvvx/TLSRPGM/issues/2)). O ESP32 gera e lê o sinal SWS direto no pino, então não depende do adaptador.

## Hardware

| ESP32-S3 | Alvo TLSR825x |
|---|---|
| 3V3 | VCC |
| GPIO4 | SWS |
| GPIO5 | RST |
| GND | GND |

- Fios diretos, sem resistor.
- **Use o 3V3, nunca o 5V.**
- Se o alvo for um aparelho ligado na rede elétrica (interruptor, tomada), **desconecte-o da rede** e alimente só a placa com o módulo, pelo ESP32.
- Os GPIOs podem ser trocados em `GPIO_SWS` / `GPIO_RST`, no início do firmware.
- O ESP32 conversa com o PC pela porta **COM** (UART0) a 2 Mbaud.

### Exemplo: módulo Tuya ZTU

No ZTU, o SWS é o **pino 4** (borda de cima, 4º a partir da direita) e o RST é o **pino 18** (borda de baixo, 4º a partir da esquerda). VCC e GND podem vir dos pinos 14 e 13, ou de pontos de teste da placa onde o módulo está. Esses pinos não têm ponto de teste próprio: os fios vão soldados nas meias-ilhas do módulo.

![Exemplo com o módulo Tuya ZTU](docs/exemplo-tuya-ztu.svg)

### Exemplo real: interruptor touch de 4 teclas (placa US-01Z-04B)

Este é o aparelho em que o gravador foi testado: um interruptor Zigbee touch de 4 teclas com ZTU. O desenho foi feito a partir de uma foto da placa de toque e mostra a posição real de cada pino do ZTU, os pontos de teste A1–A6, o conector CN2 para a placa de relés e os chips de toque U1/U2. A pinagem foi conferida com multímetro (relés, VCC/GND, CN2) e completada com a configuração de fábrica lida do próprio firmware (teclas, LEDs, backlight).

![Placa US-01Z-04B com a pinagem](docs/exemplo-placa-us-01z-04b.svg)

## Instalação

### Firmware do ESP32

Precisa do [Arduino IDE 2](https://www.arduino.cc/en/software) ou do `arduino-cli`, com o core **esp32** da Espressif (testado na versão 3.3.8).

```powershell
arduino-cli compile --fqbn esp32:esp32:esp32s3 firmware/sws-esp32
arduino-cli upload  --fqbn esp32:esp32:esp32s3 -p COM13 firmware/sws-esp32
```

No Arduino IDE: abra `firmware/sws-esp32/sws-esp32.ino`, escolha a placa **ESP32S3 Dev Module** e grave pela porta COM.

### Script do PC

Python 3 com [pyserial](https://pypi.org/project/pyserial/):

```powershell
python -m pip install pyserial
```

## Uso

```powershell
# conecta, mostra SOC ID, JEDEC, tamanho da flash e os primeiros bytes
python tools/sws_tool.py --port COM13 info

# lê a flash inteira duas vezes, compara os SHA-256 e salva com um .sha256 ao lado
python tools/sws_tool.py --port COM13 dump --out backup.bin

# diagnóstico dos tempos do SWS
python tools/sws_tool.py --port COM13 diag
```

O `dump` só salva o arquivo final se as duas leituras forem idênticas. O tamanho é detectado pelo JEDEC ID, ou passado com `--size 0x100000`. Com `--lento` ele usa o modo byte a byte.

Exemplo, num módulo ZTU:

```
# socid=5562
JEDEC da flash: c86014  (1024 KB)
Lendo 1024 KB, duas vezes.
Leitura 1:
  0x100000/0x100000   16.5 KB/s  faltam     0 s
```

## Como funciona

### SWS

- Cada bit tem **5 unidades de tempo**. **1** = 4 unidades em nível baixo + 1 em alto; **0** = 1 baixo + 4 alto.
- Cada byte vai com 1 bit de flag (1 = comando), 8 bits de dados (MSB primeiro) e 1 bit de término.
- Uma transação é `0x5a` (comando), 3 bytes de endereço (24 bits), `0x00` para escrita ou `0x80` para leitura, os dados, e por fim `0xff` (comando).
- Na leitura, o ESP32 manda um pulso baixo para cada byte e o alvo responde com 8 bits no mesmo formato. O ESP32 decide cada bit comparando o tempo em baixo com o tempo em alto.

### Ajustes que fizeram diferença

- **Unidade de tempo do ESP32: 0,8 µs** (bit de 4 µs). Com 0,4 µs o TLSR8258 não respondia de forma estável logo após o reset.
- **Velocidade do SWS do alvo (registrador `0xb2`) em `0x0c`.** No padrão (`0x05`), o alvo responde com pulsos altos de só ~0,2 µs entre bits "1" seguidos, e alguns bits se perdem. De `0x08` a `0x20` a leitura funcionou sem erros.
- **Reset + parada repetida.** O `init` segura o RST, manda o comando de parada (`0x602 = 0x05`) sem parar e repete a leitura do SOC ID até 8 vezes, porque logo após o reset a resposta é instável.

### Leitura da flash sem programa no alvo

O ESP32 usa o controlador SPI do próprio TLSR825x pelos registradores `0x0c` (dado) e `0x0d` (controle):

- **Modo lento (`F`):** para cada byte, escreve `0xff` em `0x0c` (8 clocks na flash) e lê `0x0c`.
- **Modo rápido (`A`):** depois do comando READ, coloca o SPI em modo automático (`0x0d = 0x0a`, como o `flash_read_page` do SDK da Telink) e o SWS em modo FIFO (`0xb3 = 0x80`). Assim, cada leitura de `0x0c` devolve um byte e já dispara o próximo, e **uma única transação SWS lê 4 KB**.

## Comandos do firmware

A serial aceita comandos de texto. As respostas terminam com `S` (sucesso) ou `E` (erro), e linhas que começam com `#` são comentários.

| Comando | Função |
|---|---|
| `i` | reset + parada da CPU, mostra o SOC ID |
| `s` | lê o SOC ID |
| `Raaaaaannnn` | lê `nnnn` bytes de memória ou registradores a partir de `aaaaaa` (hex) |
| `Waaaaaannnn<hex>` | escreve bytes |
| `Aaaaaaannnn` | lê a flash no modo rápido |
| `Faaaaaannnn` | lê a flash byte a byte |
| `J` | JEDEC ID da flash |
| `r0` / `r1` | RST baixo / alto |
| `g` | reinicia o alvo e deixa rodar |
| `tNN` | unidade de tempo do SWS (décimos de µs, hex) |
| `d`, `c`, `p`, `x`, `z` | diagnóstico: tempos de bits, captura de bordas, nível dos pinos, teste de fio solto, varredura de GPIOs |

## Problemas comuns

| Sintoma | O que verificar |
|---|---|
| `socid=0000` e `c` mostra `bordas=0` | O alvo não responde. Confira VCC (3,3 V entre VCC e GND), o fio do SWS e o do RST. |
| O comando `x` mostra um pino que **fica em nível baixo** depois de solto | Esse fio não chega a lugar nenhum: solda fria, fio solto ou pino errado no ESP32. |
| `z` não encontra o pino que você esperava | Em clones de ESP32-S3 a ordem dos pinos muda. Confira a serigrafia ou ajuste `GPIO_SWS`/`GPIO_RST`. |
| O SOC ID sai às vezes certo, às vezes `0000` | Normal logo após o reset. O script já tenta várias vezes. |
| As duas leituras do dump são diferentes | Fios longos ou mau contato. Encurte os fios e tente `--lento`. |
| O ESP32 não responde ao script | O cabo pode estar na porta USB nativa. Use a porta **COM** (UART). |

## Créditos

- Protocolo e temporização do SWS: [telinkdebugger](https://github.com/davidgiven/telinkdebugger), de David Given (MIT).
- Registradores e ferramentas Telink: projetos de [pvvx](https://github.com/pvvx), em especial o [TlsrComProg825x](https://github.com/pvvx/TlsrComProg825x) e o [TLSRPGM](https://github.com/pvvx/TLSRPGM).

## Licença

MIT. Veja [LICENSE](LICENSE).
