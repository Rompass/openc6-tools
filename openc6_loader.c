/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (c) 2026 Rompass and OpenC6 contributors
 */

#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <termios.h>
#include <unistd.h>
#include <time.h>

#ifndef CRTSCTS
#  define CRTSCTS 020000000000
#endif

#define CMD_ACK        0x06U
#define CMD_EOT        0x04U
#define CMD_NAK        0x15U
#define CHUNK_SIZE     64U
#define SYNC_BEACON    "##OPENC6_SYNC##"
#define SYNC_LEN       15U

static uint64_t monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ((uint64_t)ts.tv_sec * 1000ULL) + ((uint64_t)ts.tv_nsec / 1000000ULL);
}

static void delay_ms(uint32_t ms)
{
    struct timespec req = {
        .tv_sec = ms / 1000U,
        .tv_nsec = (long)(ms % 1000U) * 1000000L
    };
    nanosleep(&req, NULL);
}

static int serial_open(const char *port_name)
{
    int fd = open(port_name, O_RDWR | O_NOCTTY | O_SYNC);
    if (fd < 0) {
        perror("Failed to open serial port");
        return -1;
    }

    struct termios tty;
    if (tcgetattr(fd, &tty) != 0) {
        perror("tcgetattr failed");
        close(fd);
        return -1;
    }

    cfsetospeed(&tty, B115200);
    cfsetispeed(&tty, B115200);

    tty.c_cflag = (tty.c_cflag & ~CSIZE) | CS8;
    tty.c_iflag &= ~IGNBRK;
    tty.c_lflag = 0;
    tty.c_oflag = 0;

    /* Non-blocking read with 100ms timeout per VTIME */
    tty.c_cc[VMIN]  = 0;
    tty.c_cc[VTIME] = 1;

    tty.c_iflag &= ~(IXON | IXOFF | IXANY);
    tty.c_cflag |= (CLOCAL | CREAD);
    tty.c_cflag &= ~(PARENB | PARODD);
    tty.c_cflag &= ~CSTOPB;
    tty.c_cflag &= ~CRTSCTS;

    /* Prevent Linux from dropping DTR and hardware-resetting the ESP32 upon close */
    tty.c_cflag &= ~HUPCL;

    if (tcsetattr(fd, TCSANOW, &tty) != 0) {
        perror("tcsetattr failed");
        close(fd);
        return -1;
    }

    tcflush(fd, TCIFLUSH);
    return fd;
}

static bool serial_write_all(int fd, const void *buf, size_t len)
{
    const uint8_t *ptr = (const uint8_t *)buf;
    size_t written = 0;

    while (written < len) {
        ssize_t res = write(fd, ptr + written, len - written);
        if (res < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        written += (size_t)res;
    }
    return true;
}

static bool serial_read_byte(int fd, uint8_t *byte)
{
    ssize_t res = read(fd, byte, 1);
    return (res == 1);
}

static void draw_progress(size_t current, size_t total)
{
    const int bar_width = 50;
    float progress = (total > 0) ? ((float)current / (float)total) : 1.0f;
    int pos = (int)(bar_width * progress);

    printf("[");
    for (int i = 0; i < bar_width; ++i) {
        if (i < pos) {
            putchar('=');
        } else if (i == pos) {
            putchar('>');
        } else {
            putchar(' ');
        }
    }
    printf("] %3d %%\r", (int)(progress * 100.0f));
    fflush(stdout);
}

int main(int argc, char *argv[])
{
    printf("==========================================\n");
    printf(" OpenC6 BIOS - Payload Loader (Native USB)\n");
    printf("==========================================\n");

    if (argc != 3) {
        fprintf(stderr, "Usage: %s <serial_port> <payload.bin>\n", argv[0]);
        return EXIT_FAILURE;
    }

    const char *port_name = argv[1];
    const char *file_name = argv[2];

    /* --- 1. LOAD PAYLOAD FILE INTO MEMORY --- */
    FILE *fp = fopen(file_name, "rb");
    if (!fp) {
        fprintf(stderr, "Error: Cannot open payload file '%s': %s\n", file_name, strerror(errno));
        return EXIT_FAILURE;
    }

    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return EXIT_FAILURE;
    }
    long raw_size = ftell(fp);
    if (raw_size <= 0) {
        fprintf(stderr, "Error: Payload is empty or invalid size.\n");
        fclose(fp);
        return EXIT_FAILURE;
    }
    rewind(fp);

    size_t file_size = (size_t)raw_size;
    uint8_t *payload = (uint8_t *)malloc(file_size);
    if (!payload) {
        fprintf(stderr, "Error: Out of memory allocating %zu bytes.\n", file_size);
        fclose(fp);
        return EXIT_FAILURE;
    }

    if (fread(payload, 1, file_size, fp) != file_size) {
        fprintf(stderr, "Error: Failed reading payload binary.\n");
        free(payload);
        fclose(fp);
        return EXIT_FAILURE;
    }
    fclose(fp);

    /* --- 2. CONFIGURE SERIAL INTERFACE --- */
    int fd = serial_open(port_name);
    if (fd < 0) {
        free(payload);
        return EXIT_FAILURE;
    }

    int exit_code = EXIT_FAILURE;

    printf("Waiting for Sync Beacon '" SYNC_BEACON "' from OpenC6...\n");

    /* Rolling search buffer: zero allocations, O(1) memory */
    char sync_window[SYNC_LEN] = {0};
    bool synced = false;
    uint8_t rx_byte = 0;
    uint64_t start_time = monotonic_ms();

    while ((monotonic_ms() - start_time) < 30000ULL) {
        if (serial_read_byte(fd, &rx_byte)) {
            memmove(sync_window, sync_window + 1, SYNC_LEN - 1);
            sync_window[SYNC_LEN - 1] = (char)rx_byte;

            if (memcmp(sync_window, SYNC_BEACON, SYNC_LEN) == 0) {
                synced = true;
                break;
            }
        }
    }

    if (!synced) {
        fprintf(stderr, "\nERROR: Handshake Timeout! OpenC6 did not respond within 30s.\n");
        goto cleanup;
    }

    /* Allow remaining sync characters to leave USB line, then flush */
    delay_ms(50);
    tcflush(fd, TCIFLUSH);

    printf("OpenC6 is ready! Sending file size (%zu bytes)...\n", file_size);

    /* --- 3. SEND HANDSHAKE PREAMBLE & SIZE (6 BYTES) --- */
    uint8_t size_buf[6] = {
        0x5AU, 0xA5U,
        (uint8_t)(file_size & 0xFFU),
        (uint8_t)((file_size >> 8) & 0xFFU),
        (uint8_t)((file_size >> 16) & 0xFFU),
        (uint8_t)((file_size >> 24) & 0xFFU)
    };

    if (!serial_write_all(fd, size_buf, sizeof(size_buf))) {
        fprintf(stderr, "Error writing preamble to serial port.\n");
        goto cleanup;
    }

    uint64_t ack_wait_start = monotonic_ms();
    bool ack_received = false;

    while ((monotonic_ms() - ack_wait_start) < 5000ULL) {
        if (serial_read_byte(fd, &rx_byte)) {
            if (rx_byte == CMD_ACK) {
                ack_received = true;
                break;
            } else if (rx_byte == CMD_NAK) {
                fprintf(stderr, "\nERROR: OpenC6 rejected file size (Exceeds Sandbox Arena)!\n");
                goto cleanup;
            }
        }
    }

    if (!ack_received) {
        fprintf(stderr, "\nERROR: Timeout waiting for initial ACK.\n");
        goto cleanup;
    }

    /* --- 4. STREAM PAYLOAD CHUNKS --- */
    printf("Streaming payload to OpenC6...\n");
    size_t total_sent = 0;

    while (total_sent < file_size) {
        size_t chunk = (file_size - total_sent > CHUNK_SIZE) ? CHUNK_SIZE : (file_size - total_sent);

        if (!serial_write_all(fd, payload + total_sent, chunk)) {
            fprintf(stderr, "\nERROR: Serial write failure at offset %zu.\n", total_sent);
            goto cleanup;
        }

        uint8_t chunk_ack = 0;
        uint64_t chunk_wait = monotonic_ms();
        bool got_chunk_ack = false;

        while ((monotonic_ms() - chunk_wait) < 2000ULL) {
            if (serial_read_byte(fd, &chunk_ack) && chunk_ack == CMD_ACK) {
                got_chunk_ack = true;
                break;
            }
        }

        if (!got_chunk_ack) {
            fprintf(stderr, "\nERROR: Lost ACK at offset %zu!\n", total_sent);
            goto cleanup;
        }

        total_sent += chunk;
        draw_progress(total_sent, file_size);
    }

    /* --- 5. END OF TRANSMISSION --- */
    printf("\nTransmission Complete. Sending EOT...\n");
    uint8_t eot = CMD_EOT;
    if (!serial_write_all(fd, &eot, 1)) {
        fprintf(stderr, "Warning: Failed to transmit EOT byte.\n");
    }

    printf("SUCCESS: Payload deployed.\n");
    exit_code = EXIT_SUCCESS;

    cleanup:
    close(fd);
    free(payload);
    return exit_code;
}
