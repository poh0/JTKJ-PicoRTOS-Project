#include <FreeRTOS.h>
#include <queue.h>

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

    bool rx_rdy = 0;

    char cursor[] = "^";
    while (1) {
        if (xQueueReceive(*display_queue, &d, portMAX_DELAY) == pdTRUE) {
            switch (d.cmd) {
                //case reset transmitting side of buffers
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
                    //case write transmitting morse symbol
                case DISPLAY_CMD_SYMBOL_TX:
                    if (d.symbol != ' ') {
                        if (ma_tx_len < MAX_MORSE_SIZE) {
                            morse_tx_array[ma_tx_len] = d.symbol;
                            morse_tx_array[ma_tx_len + 1] = '\0';
                            ma_tx_len++;
                        }
                    } else {
                        //if second space in a row, append space, otherwise append the letter the morse represents
                        char letter = (ma_tx_len == 0) ? ' ' : lookup_morse(morse_tx_array);
                        rb_push(&tx_letter_buf, letter);
                        ma_tx_len = 0;
                        morse_tx_array[0] = '\0';
                    }
                    break;
                    //case recieve morse symbol
                case DISPLAY_CMD_SYMBOL_RX:
                    if (ma_rx_len < MAX_MORSE_SIZE) {
                        morse_rx_array[ma_rx_len] = d.symbol;
                        morse_rx_array[ma_rx_len + 1] = '\0';
                        ma_rx_len++;
                    }
                    break;
                    //cases recieve end signal for character(string of morse) or transmission, handle them both the same way
                    //if we recieve end of word or end of message, translate morse
                    //handle message end same way as character end (morse string end), for display they do not differ
                    //for future might be good that they are different cases...
                case DISPLAY_CMD_END_RX:
                    rx_rdy = true;
                case DISPLAY_CMD_CHAR_END_RX:
                    if (ma_rx_len > 0) {
                        rb_push(&rx_letter_buf, lookup_morse(morse_rx_array));
                        ma_rx_len = 0;
                        morse_rx_array[0] = '\0';
                    }
                    break;
                    //case recieve a space symbol
                case DISPLAY_CMD_WORD_SPACE_RX:
                    rb_push(&rx_letter_buf, ' ');
                    break;
                    //case recieve a reset signal for recieving side
                case DISPLAY_CMD_RESET_RX:
                    ma_rx_len = 0;
                    morse_rx_array[0] = '\0';
                    rx_letter_buf = (ring_buf_t){0};
                    rx_rdy = false;
                    break;
            }

            if (xSemaphoreTake(i2c_mutex, portMAX_DELAY) == pdTRUE) {
                //write morse and letter arrays in different heights
                clear_display();

                write_text_xy(0, PIXELS_PER_LINE, morse_tx_array);

                char text[BUF_SIZE + 1];

                rb_to_string(&tx_letter_buf, text, sizeof(text));
                write_text_xy(0, 2 * PIXELS_PER_LINE, text); //2nd row: write ringbuffer
                write_text_xy(1 + 6 * tx_letter_buf.count, 3 * PIXELS_PER_LINE, cursor); //3rd row: write cursor

                write_text_xy(0, 4 * PIXELS_PER_LINE, "Receive: ");
                if(rx_rdy == true){
                    write_text_xy(60, 4 * PIXELS_PER_LINE, "Done! ");
                }
                write_text_xy(0, 5 * PIXELS_PER_LINE, morse_rx_array);

                rb_to_string(&rx_letter_buf, text, sizeof(text));
                write_text_xy(0, 6 * PIXELS_PER_LINE, text); //6th row: write ringbuffer

                show_display();
                xSemaphoreGive(i2c_mutex);
            }
            if ((d.cmd == DISPLAY_CMD_CHAR_END_RX || d.cmd == DISPLAY_CMD_WORD_SPACE_RX) && rx_letter_buf.count >= BUF_SIZE) vTaskDelay(pdMS_TO_TICKS(20));
            
        }
    }
}
