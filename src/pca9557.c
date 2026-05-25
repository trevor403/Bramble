/*
 * PCA9557 8-bit I/O Expander (I2C Device Plugin)
 *
 * Emulates the NXP PCA9557 remote I/O expander at the register level.
 *
 * Input port reads are computed dynamically:
 *   - For output-configured pins (config bit = 0): reflects output latch
 *   - For input-configured pins  (config bit = 1): reflects external pin_state
 *   - Polarity register inverts the resulting byte
 *
 * Power-on defaults per datasheet:
 *   Output Port:   0xFF  (latches high)
 *   Polarity:      0x00  (no inversion)
 *   Configuration: 0xFF  (all pins as inputs)
 */

#include <string.h>
#include "pca9557.h"

uint8_t pca9557_effective(const pca9557_t *dev) {
    uint8_t config = dev->regs[PCA9557_CONFIG_REG];
    uint8_t output = dev->regs[PCA9557_OUTPUT_PORT_REG];
    return (dev->pin_state & config) | (output & ~config);
}

/* Recompute effective levels and fire on_pin_change for each flipped bit. */
static void publish_changes(pca9557_t *dev) {
    uint8_t now = pca9557_effective(dev);
    uint8_t diff = now ^ dev->prev_effective;
    if (!diff) return;
    if (dev->on_pin_change) {
        for (uint8_t pin = 0; pin < 8; pin++) {
            if (diff & (1u << pin)) {
                dev->on_pin_change(dev->user_ctx, pin,
                                   (uint8_t)((now >> pin) & 1u));
            }
        }
    }
    dev->prev_effective = now;
}

void pca9557_init(pca9557_t *dev) {
    memset(dev, 0, sizeof(*dev));
    dev->regs[PCA9557_OUTPUT_PORT_REG] = 0xFF;  /* Output latch default high */
    dev->regs[PCA9557_POLARITY_REG]    = 0x00;  /* No polarity inversion */
    dev->regs[PCA9557_CONFIG_REG]      = 0xFF;  /* All pins as inputs */
    dev->pin_state                     = 0xFF;  /* External pins default high */
    dev->prev_effective                = pca9557_effective(dev);
}

void pca9557_set_pins(pca9557_t *dev, uint8_t pin_state) {
    dev->pin_state = pin_state;
    publish_changes(dev);
}

void pca9557_set_pin(pca9557_t *dev, uint8_t pin, uint8_t value) {
    if (pin >= 8) return;
    uint8_t bit = (uint8_t)(1u << pin);
    if (value) dev->pin_state |= bit;
    else       dev->pin_state &= (uint8_t)~bit;
    publish_changes(dev);
}

/* ========================================================================
 * Input port computation (with polarity — used only for I²C reads)
 * ======================================================================== */

static uint8_t read_input_port(const pca9557_t *dev) {
    return pca9557_effective(dev) ^ dev->regs[PCA9557_POLARITY_REG];
}

/* ========================================================================
 * I2C interface callbacks
 *
 * I2C protocol:
 *   Write transaction: first byte = register address, subsequent = data
 *   Read transaction:  reads from current register pointer, auto-increments
 * ======================================================================== */

int pca9557_i2c_write(void *ctx, uint8_t data) {
    pca9557_t *dev = (pca9557_t *)ctx;

    if (!dev->ptr_set) {
        dev->reg_ptr = data & 0x03;  /* Only 4 registers (2-bit address) */
        dev->ptr_set = 1;
    } else {
        if (dev->reg_ptr != PCA9557_INPUT_PORT_REG) {
            dev->regs[dev->reg_ptr] = data;
            publish_changes(dev);
        }
        dev->reg_ptr = (dev->reg_ptr + 1) & 0x03;
    }

    return 0;  /* ACK */
}

uint8_t pca9557_i2c_read(void *ctx) {
    pca9557_t *dev = (pca9557_t *)ctx;
    uint8_t val;

    if (dev->reg_ptr == PCA9557_INPUT_PORT_REG) {
        val = read_input_port(dev);
    } else {
        val = dev->regs[dev->reg_ptr];
    }

    dev->reg_ptr = (dev->reg_ptr + 1) & 0x03;
    return val;
}

void pca9557_i2c_start(void *ctx) {
    pca9557_t *dev = (pca9557_t *)ctx;
    dev->ptr_set = 0;  /* Next write byte will be register address */
}

void pca9557_i2c_stop(void *ctx) {
    (void)ctx;
}
