#include <FreeRTOS.h>
#include <queue.h>
#include <string.h>

#include "morse.h"
#include "display.h"

#include "tkjhat/sdk.h"
#include "ringbuffer.h"

#define MAX_MORSE_SIZE 16
#define PIXELS_PER_LINE 9

void display_task(void *arg){
    QueueHandle_t *display_queue = (QueueHandle_t *)arg;
    display_data_t d;

    //work with 2 data structures per direction: morse array and letter ringbuffer tx and rx
    uint8_t ma_tx_len = 0;
    char morse_tx_array[MAX_MORSE_SIZE + 1] = ""; //fits MAX_MORSE_SIZE chars and null termination (longest morse translation is 5 chars anyway)
    ring_buf_t tx_letter_buf = {0};

    uint8_t ma_rx_len = 0;
    char morse_rx_array[MAX_MORSE_SIZE + 1] = "";
    ring_buf_t rx_letter_buf = {0};

    while (1) {
        if (xQueueReceive(*display_queue, &d, portMAX_DELAY) == pdTRUE) {
            switch (d.cmd) {
                case DISPLAY_CMD_RESET_TX:
                    ma_tx_len = 0;
                    morse_tx_array[0] = '\0';
                    tx_letter_buf = (ring_buf_t){0};
                    if (xSemaphoreTake(i2c_mutex, portMAX_DELAY) == pdTRUE) {
                        write_text_xy(0, 0 * PIXELS_PER_LINE, "Sent! ");
                        show_display();
                        xSemaphoreGive(i2c_mutex);
                    }
                    continue;

                case DISPLAY_CMD_SYMBOL_TX:
                    if (d.symbol != ' ') {
                        if (ma_tx_len < MAX_MORSE_SIZE) {
                            morse_tx_array[ma_tx_len] = d.symbol;
                            morse_tx_array[ma_tx_len + 1] = '\0';
                            ma_tx_len++;
                        }
                    } else {
                        char letter = (ma_tx_len == 0) ? ' ' : lookup_morse(morse_tx_array);
                        rb_push(&tx_letter_buf, letter);
                        ma_tx_len = 0;
                        morse_tx_array[0] = '\0';
                    }
                    break;

                case DISPLAY_CMD_SYMBOL_RX:
                    if (ma_rx_len < MAX_MORSE_SIZE) {
                        morse_rx_array[ma_rx_len] = d.symbol;
                        morse_rx_array[ma_rx_len + 1] = '\0';
                        ma_rx_len++;
                    }
                    break;

                case DISPLAY_CMD_CHAR_END_RX:
                case DISPLAY_CMD_END_RX:
                    if (ma_rx_len > 0) {
                        rb_push(&rx_letter_buf, lookup_morse(morse_rx_array));
                        ma_rx_len = 0;
                        morse_rx_array[0] = '\0';
                    }
                    break;

                case DISPLAY_CMD_WORD_SPACE_RX:
                    rb_push(&rx_letter_buf, ' ');
                    break;

                case DISPLAY_CMD_RESET_RX:
                    ma_rx_len = 0;
                    morse_rx_array[0] = '\0';
                    rx_letter_buf = (ring_buf_t){0};
                    break;
            }

            if (uxQueueMessagesWaiting(*display_queue) > 0) {
                continue;
            }

            if (xSemaphoreTake(i2c_mutex, portMAX_DELAY) == pdTRUE) {
                //write morse and letter arrays in different heights
                clear_display();

                write_text_xy(0, PIXELS_PER_LINE, morse_tx_array);

                char text[BUF_SIZE + 1];

                rb_to_string(&tx_letter_buf, text, sizeof(text));
                write_text_xy(0, 2 * PIXELS_PER_LINE, text); //2nd row: write ringbuffer

                write_text_xy(0, 4 * PIXELS_PER_LINE, "Recieved: ");
                write_text_xy(0, 5 * PIXELS_PER_LINE, morse_rx_array);

                rb_to_string(&rx_letter_buf, text, sizeof(text));
                write_text_xy(0, 6 * PIXELS_PER_LINE, text); //6th row: write ringbuffer

                show_display();
                xSemaphoreGive(i2c_mutex);
            }
        }
    }
}
