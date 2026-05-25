#ifndef PCA9557_H
#define PCA9557_H

#include <stdint.h>

/* ========================================================================
 * PCA9557 8-bit I/O Expander (I2C Device Plugin)
 *
 * Emulates the NXP PCA9557 remote 8-bit I/O expander over I2C.
 *
 * Register map:
 *   0x00  Input Port     (read-only, reflects pin state with polarity)
 *   0x01  Output Port    (output latch; default 0xFF)
 *   0x02  Polarity       (1 = invert corresponding input bit; default 0x00)
 *   0x03  Configuration  (1 = input, 0 = output; default 0xFF all inputs)
 *
 * I2C protocol: write sets register pointer, subsequent reads/writes
 * operate at that address with auto-increment.
 *
 * Usage:
 *   pca9557_t pca9557;
 *   pca9557_init(&pca9557);
 *   i2c_attach_device(i2c_num, PCA9557_I2C_ADDRESS,
 *                     pca9557_i2c_write, pca9557_i2c_read,
 *                     pca9557_i2c_start, pca9557_i2c_stop, &pca9557);
 * ======================================================================== */

/* Upper 7-bit addr >>1 */
#define PCA9557_I2C_ADDRESS 0x20

/* Register addresses */
#define PCA9557_INPUT_PORT_REG  0x00
#define PCA9557_OUTPUT_PORT_REG 0x01
#define PCA9557_POLARITY_REG    0x02
#define PCA9557_CONFIG_REG      0x03

/* PCA9557 device state */
typedef struct pca9557_s {
    uint8_t regs[4];        /* Register file: [0]=output, [1]=polarity, [2]=config */
    uint8_t pin_state;      /* External pin state presented to input-configured pins */
    uint8_t reg_ptr;        /* Current register pointer */
    int     ptr_set;        /* Register pointer has been set */
    uint8_t prev_effective; /* Last-published effective external level byte */
    void  (*on_pin_change)(void *user, uint8_t pin, uint8_t value);
    void   *user_ctx;
} pca9557_t;

/* Initialize PCA9557 with power-on defaults */
void pca9557_init(pca9557_t *dev);

/* Simulate external logic levels on input-configured pins (bitmask) */
void pca9557_set_pins(pca9557_t *dev, uint8_t pin_state);

/* Drive a single bit of the external pin_state (used by the remote bridge). */
void pca9557_set_pin(pca9557_t *dev, uint8_t pin, uint8_t value);

/* Current effective external pin levels (output latch on output-configured
 * pins, pin_state on input-configured pins). Polarity-independent — polarity
 * only affects what the INPUT_PORT register read returns to firmware. */
uint8_t pca9557_effective(const pca9557_t *dev);

/* I2C device callbacks (for i2c_attach_device) */
int     pca9557_i2c_write(void *ctx, uint8_t data);
uint8_t pca9557_i2c_read(void *ctx);
void    pca9557_i2c_start(void *ctx);
void    pca9557_i2c_stop(void *ctx);

#endif /* PCA9557_H */
