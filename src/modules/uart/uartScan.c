#include "uartScan.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hardware/clocks.h"
#include "hardware/irq.h"
#include "hardware/pio.h"
#include "hardware/structs/systick.h"
#include "hardware/sync.h"
#include "pico/stdio_usb.h"
#include "pico/stdlib.h"
#include "uart.pio.h"

#define CHANNELS    16
#define ALL         0xffffu
#define MAX_EDGES   1500
#define MIN_PULSES  12
#define KEY_LEAVE   0x1d        // Ctrl-]

// ---------------------------------------------------------------- listening

static uint32_t edgeTime[MAX_EDGES];
static uint16_t edgeLevel[MAX_EDGES];

static uint32_t pulledUp, pulledDown; // before

static void allInputs(void)
{
    pulledUp = pulledDown = 0;
    for (uint i = 0; i < CHANNELS; i++) {
        pulledUp |= (uint32_t)gpio_is_pulled_up(i) << i;
        pulledDown |= (uint32_t)gpio_is_pulled_down(i) << i;
        gpio_init(i);
        gpio_set_dir(i, GPIO_IN);
        gpio_pull_up(i);        // as an idle line, keeps open channels quiet
    }
}

static void restoreInputs(void)
{
    for (uint i = 0; i < CHANNELS; i++) {
        gpio_init(i);
        gpio_set_pulls(i, pulledUp >> i & 1, pulledDown >> i & 1);
    }
}

// Records level changes until the lines are quiet, 100 ms at most. Interrupts are
// off meanwhile, they would falsify the widths. Entry 0 is the level before.
static int __not_in_flash_func(record)(uint16_t before)
{
    const uint32_t quiet = clock_get_hz(clk_sys) / 100, longest = clock_get_hz(clk_sys) / 10;
    const uint32_t saved = save_and_disable_interrupts();
    systick_hw->rvr = 0xffffff;
    systick_hw->cvr = 0;
    systick_hw->csr = 5;
    uint16_t last = before;
    uint32_t lastTime = 0;
    int n = 1;
    edgeLevel[0] = before;
    edgeTime[0] = 0;
    const uint32_t start = systick_hw->cvr;
    while (n < MAX_EDGES) {
        const uint16_t now = sio_hw->gpio_in & ALL;
        const uint32_t t = (start - systick_hw->cvr) & 0xffffff;
        if (now != last) {
            edgeLevel[n] = last = now;
            edgeTime[n++] = lastTime = t;
        } else if (t - lastTime > quiet || t > longest)
            break;
    }
    systick_hw->csr = 0;
    restore_interrupts(saved);
    return n;
}

static uint32_t standardRate(uint32_t measured)
{
    static const uint32_t rates[] = {300, 600, 1200, 2400, 4800, 9600, 14400, 19200, 28800, 31250, 38400, 57600, 74880,
                                     115200, 230400, 250000, 460800, 500000, 921600, 1000000};
    uint32_t best = 0, off = UINT32_MAX;
    for (size_t i = 0; i < count_of(rates); i++) {
        const uint32_t d = rates[i] > measured ? rates[i] - measured : measured - rates[i];
        if (d < off) {
            off = d;
            best = rates[i];
        }
    }
    return off <= best / 20 ? best : measured;
}

// The baud rate if what was recorded on this channel is 8N1, otherwise 0.
static uint32_t judge(int ch, int n, uint32_t *measured)
{
    static uint32_t at[MAX_EDGES]; // the changes of this channel alone
    const uint32_t clock = clock_get_hz(clk_sys);
    int m = 0;
    for (int i = 1; i < n; i++)
        if ((edgeLevel[i] ^ edgeLevel[i - 1]) >> ch & 1)
            at[m++] = edgeTime[i];
    if (m <= MIN_PULSES || !(edgeLevel[0] >> ch & 1)) // a UART is high when idle
        return 0;
    uint32_t shortest = UINT32_MAX;
    for (int i = 1; i < m; i++)
        shortest = MIN(shortest, at[i] - at[i - 1]);
    if (shortest < clock / 1100000 || shortest > clock / 290)
        return 0;
    // One bit: the mean of all short pulses. Low and high ones differ on slow edges.
    uint64_t sum = 0;
    uint32_t count = 0;
    for (int i = 1; i < m; i++) {
        const uint32_t w = at[i] - at[i - 1];
        if (w < shortest + shortest / 2) {
            sum += w;
            count++;
        }
    }
    *measured = (uint32_t)((uint64_t)clock * count / sum);
    const uint32_t rate = standardRate(*measured);
    const float bit = (float)clock / rate;

    // Read it as 8N1 with this rate. at[] begins with a falling edge.
    int good = 0, bad = 0;
    for (int i = 0; i < m;) {
        if (i & 1) { // low to high, no start bit
            i++;
            continue;
        }
        const float stop = at[i] + 9.5f * bit;
        int j = i;
        while (j + 1 < m && at[j + 1] < stop)
            j++;
        if (j == m - 1 && !(j & 1)) // cut off
            break;
        if (j & 1)
            good++;
        else
            bad++;
        i = j + 1;
    }
    return good >= 3 && good >= 9 * bad ? rate : 0;
}

void uartScan(void)
{
    printf("     Listening on channels 0 to %d. Press any key to stop.\r\n\r\n", CHANNELS - 1);
    fflush(stdout);
    allInputs();
    sleep_ms(2);
    uint16_t idle = sio_hw->gpio_in & ALL;
    while (getchar_timeout_us(0) == PICO_ERROR_TIMEOUT && stdio_usb_connected()) {
        const absolute_time_t until = make_timeout_time_ms(20);
        uint16_t now = idle;
        while (now == idle && !time_reached(until))
            now = sio_hw->gpio_in & ALL;
        if (now == idle)
            continue;
        const int n = record(idle);
        for (int ch = 0; ch < CHANNELS; ch++) {
            uint32_t measured = 0;
            const uint32_t rate = judge(ch, n, &measured);
            if (rate)
                printf("     [ UART ]  TXD=CH%d  Baud=%lu  (measured %lu)\r\n", ch, rate, measured);
        }
        fflush(stdout);
        idle = sio_hw->gpio_in & ALL;
    }
    restoreInputs();
    printf("\r\n     Stopped.\r\n\r\n");
}

// ---------------------------------------------------------------- terminal

static const PIO pio = pio0;
static uint rxSm;
static uint8_t ring[8192];
static volatile uint32_t head, tail;

static void __not_in_flash_func(received)(void)
{
    while (!pio_sm_is_rx_fifo_empty(pio, rxSm)) {
        const uint8_t c = pio->rxf[rxSm] >> 24;
        if (head - tail < sizeof ring)
            ring[head++ % sizeof ring] = c;
    }
}

static bool readLine(char *s, size_t size)
{
    size_t n = 0;
    for (;;) {
        const int c = getchar_timeout_us(100000);
        if (c == PICO_ERROR_TIMEOUT) {
            if (!stdio_usb_connected())
                return false;
            continue;
        }
        if (c == '\r' || c == '\n')
            break;
        if (n + 1 < size && isprint(c)) {
            s[n++] = (char)c;
            putchar(c);
            fflush(stdout);
        }
    }
    s[n] = 0;
    printf("\r\n");
    return true;
}

static void connect(int txd, int rxd, uint32_t baud)
{
    const float div = (float)clock_get_hz(clk_sys) / (8 * baud);
    allInputs();
    head = tail = 0;
    const uint rxAt = pio_add_program(pio, &uart_any_rx_program), txAt = pio_add_program(pio, &uart_any_tx_program);
    rxSm = pio_claim_unused_sm(pio, true);
    const uint txSm = pio_claim_unused_sm(pio, true);

    pio_sm_config c = uart_any_rx_program_get_default_config(rxAt);
    sm_config_set_in_pins(&c, txd);
    sm_config_set_jmp_pin(&c, txd);
    sm_config_set_in_shift(&c, true, false, 32);
    sm_config_set_fifo_join(&c, PIO_FIFO_JOIN_RX);
    sm_config_set_clkdiv(&c, div);
    pio_sm_init(pio, rxSm, rxAt, &c);

    if (rxd >= 0) {
        c = uart_any_tx_program_get_default_config(txAt);
        sm_config_set_out_pins(&c, rxd, 1);
        sm_config_set_sideset_pins(&c, rxd);
        sm_config_set_out_shift(&c, true, false, 32);
        sm_config_set_clkdiv(&c, div);
        pio_sm_set_pins_with_mask(pio, txSm, 1u << rxd, 1u << rxd);
        pio_sm_set_pindirs_with_mask(pio, txSm, 1u << rxd, 1u << rxd);
        gpio_set_drive_strength(rxd, GPIO_DRIVE_STRENGTH_2MA); // it may be an output of the board after all
        pio_gpio_init(pio, rxd);
        pio_sm_init(pio, txSm, txAt, &c);
        pio_sm_set_enabled(pio, txSm, true);
    }
    irq_set_exclusive_handler(PIO0_IRQ_0, received);
    pio_set_irq0_source_enabled(pio, (enum pio_interrupt_source)(pis_sm0_rx_fifo_not_empty + rxSm), true);
    irq_set_enabled(PIO0_IRQ_0, true);
    pio_sm_set_enabled(pio, rxSm, true);

    fflush(stdout);
    stdio_set_translate_crlf(&stdio_usb, false);
    while (stdio_usb_connected()) {
        uint8_t part[64];
        int n = 0;
        while (n < (int)sizeof part && tail != head)
            part[n++] = ring[tail++ % sizeof ring];
        if (n) {
            fwrite(part, 1, n, stdout);
            fflush(stdout);
        }
        if (rxd >= 0 && pio_sm_is_tx_fifo_full(pio, txSm))
            continue;
        const int key = getchar_timeout_us(0);
        if (key == KEY_LEAVE)
            break;
        if (key >= 0 && rxd >= 0)
            pio_sm_put(pio, txSm, (uint32_t)key);
    }
    if (rxd >= 0) { // let the last characters out
        while (!pio_sm_is_tx_fifo_empty(pio, txSm))
            tight_loop_contents();
        sleep_us(11000000 / baud);
    }
    stdio_set_translate_crlf(&stdio_usb, true);

    irq_set_enabled(PIO0_IRQ_0, false);
    pio_set_irq0_source_enabled(pio, (enum pio_interrupt_source)(pis_sm0_rx_fifo_not_empty + rxSm), false);
    irq_remove_handler(PIO0_IRQ_0, received);
    pio_sm_set_enabled(pio, rxSm, false);
    pio_sm_set_enabled(pio, txSm, false);
    if (rxd >= 0)
        gpio_set_drive_strength(rxd, GPIO_DRIVE_STRENGTH_4MA);
    restoreInputs();
    pio_sm_unclaim(pio, rxSm);
    pio_sm_unclaim(pio, txSm);
    pio_remove_program(pio, &uart_any_rx_program, rxAt);
    pio_remove_program(pio, &uart_any_tx_program, txAt);
}

void uartTerminal(void)
{
    char s[40], *end;
    printf("     Enter TXD channel, RXD channel (or -) and baud rate, for example 0,1,115200: ");
    fflush(stdout);
    if (!readLine(s, sizeof s))
        return;
    const long txd = strtol(s, &end, 10);
    long rxd = -1, baud = 0;
    bool ok = end != s && *end == ',';
    if (ok) {
        char *from = end + 1;
        if (*from == '-')
            end = from + 1;
        else
            rxd = strtol(from, &end, 10);
        ok = end != from && *end == ',' && rxd >= -1;
        if (ok)
            baud = strtol(end + 1, &end, 10);
    }
    if (!ok || *end || txd < 0 || txd >= CHANNELS || rxd >= CHANNELS || rxd == txd || baud < 300 || baud > 1000000) {
        printf("     Not possible.\r\n\r\n");
        return;
    }
    printf("     Connected, Ctrl-] ends it.\r\n\r\n");
    connect((int)txd, (int)rxd, (uint32_t)baud);
    printf("\r\n\r\n     Disconnected.\r\n\r\n");
}
