#include "cli_control.h"

#include <furi.h>
#include <furi_hal.h>

/* Local ESP32 CLI services use the newer CliRegistry/CliShell/Pipe API rather
 * than the old global CliSession internals (cli_i.h, cli_vcp) targeted by the
 * original app. Keep the bridge buildable and provide the stream buffers the
 * GUI expects; command injection into the local CLI service is not available
 * through its public FAP API. */

FuriStreamBuffer* cli_tx_stream = NULL;
FuriStreamBuffer* cli_rx_stream = NULL;

void clicontrol_hijack(size_t tx_size, size_t rx_size) {
    if(cli_rx_stream != NULL && cli_tx_stream != NULL) {
        return;
    }
    if(!cli_rx_stream) cli_rx_stream = furi_stream_buffer_alloc(rx_size, 1);
    if(!cli_tx_stream) cli_tx_stream = furi_stream_buffer_alloc(tx_size, 1);
}

void clicontrol_unhijack(bool persist) {
    UNUSED(persist);
    if(cli_rx_stream != NULL) {
        furi_stream_buffer_free(cli_rx_stream);
        cli_rx_stream = NULL;
    }
    if(cli_tx_stream != NULL) {
        furi_stream_buffer_free(cli_tx_stream);
        cli_tx_stream = NULL;
    }
}
