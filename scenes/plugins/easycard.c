/*
 * Parser for the Taiwan EasyCard SuperCard (悠遊卡 / 超級悠遊卡)
 *
 * The SuperCard is a Java Card with an EasyCard application that can be read
 * without any key. Its MIFARE Classic side is an empty shell. Older EasyCards
 * that are plain MIFARE Classic are not handled here.
 *
 * Protocol, as used by the official phone app (read only, nothing is written):
 *   1. SELECT the EasyCard AID
 *   2. 80 30 00 00 + list of (file, record) pairs: returns the card info. Until
 *      it is sent, READ RECORD answers 6985, and any failed read locks the card
 *      again.
 *   3. READ RECORD on file 3 (metro counter) and file 30 (history)
 *
 * All numbers are little endian. Times are Taiwan local time stored as if they
 * were UTC, so no offset must be added.
 */

#include <flipper_application.h>
#include "../../metroflip_i.h"

#include <dolphin/dolphin.h>
#include <datetime.h>
#include <lib/nfc/protocols/iso14443_4a/iso14443_4a_poller.h>
#include <toolbox/stream/buffered_file_stream.h>

#include "../../api/easycard/easycard_apdu.h"
#include "../../api/metroflip/metroflip_api.h"
#include "../../metroflip_plugins.h"

#define TAG "Metroflip:Scene:EasyCard"

#define EASYCARD_STATIONS_PATH APP_ASSETS_PATH("easycard/stations.txt")

#define EASYCARD_BUFFER_SIZE 256
#define EASYCARD_SW_OK       0x9000

#define EASYCARD_FILE_METRO           3
#define EASYCARD_FILE_METRO_RECORD    2
#define EASYCARD_FILE_HISTORY         30
#define EASYCARD_HISTORY_COUNT        12
#define EASYCARD_HISTORY_RECORD_SIZE  32
#define EASYCARD_METRO_RECORD_SIZE    26
#define EASYCARD_INFO_SIZE            249

/* Card info offsets */
#define INFO_CARD_NUMBER      1 /* 8 bytes BCD */
#define INFO_ISSUED           16
#define INFO_EXPIRES          20
#define INFO_MAX_BALANCE      24
#define INFO_MIN_BALANCE      27
#define INFO_BALANCE          39
#define INFO_COUNTER          42
#define INFO_TOPUP_TIME       87
#define INFO_TOPUP_AMOUNT     92
#define INFO_TOPUP_BALANCE    95
#define INFO_TOPUP_LOCATION   98
#define INFO_TOPUP_MACHINE    103

/* History record offsets */
#define HISTORY_COUNTER  0
#define HISTORY_TIME     3
#define HISTORY_TYPE     7
#define HISTORY_AMOUNT   8
#define HISTORY_BALANCE  11
#define HISTORY_LOCATION 14
#define HISTORY_MACHINE  19

/* Metro counter record offsets */
#define METRO_STATION   6
#define METRO_RIDES     8
#define METRO_FARES     10
#define METRO_LAST_EXIT 12

typedef enum {
    EasyCardTypeMetroEntry = 0x00,
    EasyCardTypeMetroExit = 0x11,
    EasyCardTypePurchase = 0x20,
    EasyCardTypeTopUp = 0x30,
} EasyCardType;

typedef struct {
    uint8_t info[EASYCARD_INFO_SIZE];
    uint8_t metro[EASYCARD_METRO_RECORD_SIZE];
    uint8_t history[EASYCARD_HISTORY_COUNT][EASYCARD_HISTORY_RECORD_SIZE];
    uint8_t history_count;
    bool has_metro;
} EasyCardData;

/* Filled by the poller thread, displayed by the main thread once it receives
   MetroflipCustomEventPollerSuccess. */
static EasyCardData easycard_data;
static bool easycard_retry_shown;

/* ── Reading (poller thread) ── */

typedef struct {
    Iso14443_4aPoller* poller;
    BitBuffer* tx;
    BitBuffer* rx;
    uint16_t sw; /* status word of the last answered command */
} EasyCardSession;

/* Returns false only if the exchange itself failed; check session->sw for the
   card's answer. */
static bool easycard_send(EasyCardSession* session, const uint8_t* apdu, size_t apdu_len) {
    bit_buffer_reset(session->rx);
    bit_buffer_copy_bytes(session->tx, apdu, apdu_len);

    Iso14443_4aError error =
        iso14443_4a_poller_send_block(session->poller, session->tx, session->rx);
    size_t len = bit_buffer_get_size_bytes(session->rx);
    if(error != Iso14443_4aErrorNone || len < 2) {
        FURI_LOG_W(TAG, "APDU %02X%02X failed: %d", apdu[0], apdu[1], error);
        return false;
    }

    session->sw = (bit_buffer_get_byte(session->rx, len - 2) << 8) |
                  bit_buffer_get_byte(session->rx, len - 1);
    return true;
}

/* Copy the last answer without its status word. False if it is an error or not
   exactly `size` bytes long. */
static bool easycard_get_reply(const EasyCardSession* session, uint8_t* out, size_t size) {
    if(session->sw != EASYCARD_SW_OK) return false;
    if(bit_buffer_get_size_bytes(session->rx) != size + 2) return false;
    memcpy(out, bit_buffer_get_data(session->rx), size);
    return true;
}

static bool easycard_send_info(EasyCardSession* session) {
    /* Exactly the command the phone app sends: records 1/2, 1/3, 2/2 and 2/1 */
    static const uint8_t info_apdu[] =
        {0x80, 0x30, 0x00, 0x00, 0x08, 0x01, 0x02, 0x01, 0x03, 0x02, 0x02, 0x02, 0x01};
    return easycard_send(session, info_apdu, sizeof(info_apdu));
}

static bool easycard_send_read_record(EasyCardSession* session, uint8_t file, uint8_t record) {
    const uint8_t apdu[] = {0x00, 0xB2, record, (file << 3) | 0x04, 0x00};
    return easycard_send(session, apdu, sizeof(apdu));
}

static bool easycard_is_blank(const uint8_t* data, size_t size) {
    for(size_t i = 0; i < size; i++) {
        if(data[i]) return false;
    }
    return true;
}

/* Returns false if the card was lost, otherwise sets the event to report. */
static bool
    easycard_read_card(EasyCardSession* session, EasyCardData* data, uint32_t* result_event) {
    memset(data, 0, sizeof(EasyCardData));

    if(!easycard_send(session, easycard_select_apdu, sizeof(easycard_select_apdu))) return false;
    if(session->sw != EASYCARD_SW_OK) {
        FURI_LOG_W(TAG, "Not an EasyCard, SW %04X", session->sw);
        *result_event = MetroflipCustomEventWrongCard;
        return true;
    }

    if(!easycard_send_info(session)) return false;
    if(!easycard_get_reply(session, data->info, sizeof(data->info))) {
        FURI_LOG_E(TAG, "Unexpected card info reply, SW %04X", session->sw);
        *result_event = MetroflipCustomEventPollerFail;
        return true;
    }

    if(!easycard_send_read_record(session, EASYCARD_FILE_METRO, EASYCARD_FILE_METRO_RECORD)) {
        return false;
    }
    data->has_metro = easycard_get_reply(session, data->metro, sizeof(data->metro)) &&
                      !easycard_is_blank(data->metro, sizeof(data->metro));
    if(session->sw != EASYCARD_SW_OK) {
        /* The failed read locked the card again */
        if(!easycard_send_info(session)) return false;
    }

    /* Newest first; unused records are blank */
    for(uint8_t i = 0; i < EASYCARD_HISTORY_COUNT; i++) {
        if(!easycard_send_read_record(session, EASYCARD_FILE_HISTORY, i + 1)) return false;
        uint8_t* record = data->history[data->history_count];
        if(!easycard_get_reply(session, record, EASYCARD_HISTORY_RECORD_SIZE)) break;
        if(easycard_is_blank(record, EASYCARD_HISTORY_RECORD_SIZE)) break;
        data->history_count++;
    }

    *result_event = MetroflipCustomEventPollerSuccess;
    return true;
}

static NfcCommand easycard_poller_callback(NfcGenericEvent event, void* context) {
    furi_assert(event.protocol == NfcProtocolIso14443_4a);

    Metroflip* app = context;
    const Iso14443_4aPollerEvent* iso14443_4a_event = event.event_data;
    if(iso14443_4a_event->type != Iso14443_4aPollerEventTypeReady) return NfcCommandContinue;

    EasyCardSession session = {
        .poller = event.instance,
        .tx = bit_buffer_alloc(EASYCARD_BUFFER_SIZE),
        .rx = bit_buffer_alloc(EASYCARD_BUFFER_SIZE),
    };
    uint32_t result_event = 0;
    bool done = easycard_read_card(&session, &easycard_data, &result_event);
    bit_buffer_free(session.tx);
    bit_buffer_free(session.rx);

    if(done) {
        view_dispatcher_send_custom_event(app->view_dispatcher, result_event);
        return NfcCommandStop;
    }

    /* The card moved away mid-read: start over from activation */
    if(!easycard_retry_shown) {
        easycard_retry_shown = true;
        view_dispatcher_send_custom_event(app->view_dispatcher, MetroflipCustomEventCardLost);
    }
    iso14443_4a_poller_halt(session.poller);
    furi_delay_ms(100);
    return NfcCommandContinue;
}

/* ── Decoding and display (main thread) ── */

static uint32_t easycard_get_uint(const uint8_t* data, uint8_t size) {
    uint32_t value = 0;
    for(uint8_t i = 0; i < size; i++) {
        value |= (uint32_t)data[i] << (8 * i);
    }
    return value;
}

static int32_t easycard_get_int24(const uint8_t* data) {
    int32_t value = easycard_get_uint(data, 3);
    return (value & 0x800000) ? value - 0x1000000 : value;
}

static void easycard_add_money(View* view, uint8_t page, const char* label, int32_t amount) {
    char val[METROFLIP_CARD_VIEW_VALUE_LEN];
    snprintf(val, sizeof(val), "NT$%ld", (long)amount);
    metroflip_card_view_add_field(view, page, label, val, false);
}

static void easycard_add_number(View* view, uint8_t page, const char* label, uint32_t number) {
    char val[METROFLIP_CARD_VIEW_VALUE_LEN];
    snprintf(val, sizeof(val), "%lu", (unsigned long)number);
    metroflip_card_view_add_field(view, page, label, val, false);
}

static void easycard_add_time(
    View* view,
    uint8_t page,
    const char* label,
    const uint8_t* data,
    bool with_time) {
    DateTime dt = {0};
    datetime_timestamp_to_datetime(easycard_get_uint(data, 4), &dt);

    char val[METROFLIP_CARD_VIEW_VALUE_LEN];
    int len = snprintf(val, sizeof(val), "%04u-%02u-%02u", dt.year, dt.month, dt.day);
    if(with_time) {
        snprintf(
            val + len, sizeof(val) - len, " %02u:%02u:%02u", dt.hour, dt.minute, dt.second);
    }
    metroflip_card_view_add_field(view, page, label, val, false);
}

static void easycard_add_machine(View* view, uint8_t page, const uint8_t* data) {
    char val[METROFLIP_CARD_VIEW_VALUE_LEN];
    snprintf(
        val,
        sizeof(val),
        "%02X%02X%02X%02X%02X%02X",
        data[0],
        data[1],
        data[2],
        data[3],
        data[4],
        data[5]);
    metroflip_card_view_add_field(view, page, "Machine", val, false);
}

/* Look the station up in stations.txt, lines of "0xID,Name" */
static void easycard_add_station(View* view, uint8_t page, Stream* stations, uint8_t id) {
    char val[METROFLIP_CARD_VIEW_VALUE_LEN];
    snprintf(val, sizeof(val), "Unknown (0x%02X)", id);

    FuriString* line = furi_string_alloc();
    if(stations) stream_rewind(stations);
    while(stations && stream_read_line(stations, line)) {
        char* name = NULL;
        unsigned long line_id = strtoul(furi_string_get_cstr(line), &name, 16);
        if(*name != ',' || line_id != id) continue;
        furi_string_right(line, name + 1 - furi_string_get_cstr(line));
        furi_string_trim(line);
        strlcpy(val, furi_string_get_cstr(line), sizeof(val));
        break;
    }
    furi_string_free(line);

    metroflip_card_view_add_field(view, page, "Station", val, false);
}

/* Metro locations are 02 00 00 <station> 00. Shops use another, unknown layout. */
static void
    easycard_add_location(View* view, uint8_t page, Stream* stations, const uint8_t* data) {
    if(data[0] == 0x02 && data[1] == 0x00 && data[2] == 0x00) {
        easycard_add_station(view, page, stations, data[3]);
    }
}

static void easycard_add_history_page(View* view, Stream* stations, const uint8_t* record) {
    const uint8_t type = record[HISTORY_TYPE];
    char header[METROFLIP_CARD_VIEW_HEADER_LEN];
    switch(type) {
    case EasyCardTypeMetroEntry:
        strlcpy(header, "Metro Entry", sizeof(header));
        break;
    case EasyCardTypeMetroExit:
        strlcpy(header, "Metro Exit", sizeof(header));
        break;
    case EasyCardTypePurchase:
        strlcpy(header, "Purchase", sizeof(header));
        break;
    case EasyCardTypeTopUp:
        strlcpy(header, "Top-up", sizeof(header));
        break;
    default:
        snprintf(header, sizeof(header), "Unknown Type 0x%02X", type);
        break;
    }

    uint8_t p = metroflip_card_view_add_page(view, header);
    easycard_add_time(view, p, "Time", &record[HISTORY_TIME], true);
    easycard_add_location(view, p, stations, &record[HISTORY_LOCATION]);
    if(type != EasyCardTypeMetroEntry) {
        easycard_add_money(view, p, "Amount", easycard_get_uint(&record[HISTORY_AMOUNT], 3));
    }
    easycard_add_money(view, p, "Balance", easycard_get_int24(&record[HISTORY_BALANCE]));
    easycard_add_number(view, p, "Counter", easycard_get_uint(&record[HISTORY_COUNTER], 3));
    easycard_add_machine(view, p, &record[HISTORY_MACHINE]);
}

static void easycard_show_card_view(Metroflip* app, const EasyCardData* data) {
    const uint8_t* info = data->info;
    char val[METROFLIP_CARD_VIEW_VALUE_LEN];

    Storage* storage = furi_record_open(RECORD_STORAGE);
    Stream* stations = buffered_file_stream_alloc(storage);
    if(!buffered_file_stream_open(
           stations, EASYCARD_STATIONS_PATH, FSAM_READ, FSOM_OPEN_EXISTING)) {
        /* Without the list, stations are shown by their id */
        FURI_LOG_E(TAG, "Failed to open station list");
        buffered_file_stream_close(stations);
        stream_free(stations);
        stations = NULL;
    }

    View* view = metroflip_card_view_alloc(app);
    metroflip_card_view_set_title(view, "EasyCard");

    uint8_t p = metroflip_card_view_add_page(view, "Card Info");
    snprintf(val, sizeof(val), "NT$%ld", (long)easycard_get_int24(&info[INFO_BALANCE]));
    metroflip_card_view_add_field(view, p, "Balance", val, true);
    const uint8_t* number = &info[INFO_CARD_NUMBER];
    snprintf(
        val,
        sizeof(val),
        "%02X%02X %02X%02X %02X%02X %02X%02X",
        number[0],
        number[1],
        number[2],
        number[3],
        number[4],
        number[5],
        number[6],
        number[7]);
    metroflip_card_view_add_field(view, p, "Number", val, false);
    easycard_add_number(view, p, "Counter", easycard_get_uint(&info[INFO_COUNTER], 3));
    easycard_add_time(view, p, "Issued", &info[INFO_ISSUED], false);
    easycard_add_time(view, p, "Expires", &info[INFO_EXPIRES], false);
    easycard_add_money(view, p, "Max balance", easycard_get_int24(&info[INFO_MAX_BALANCE]));
    easycard_add_money(view, p, "Min balance", easycard_get_int24(&info[INFO_MIN_BALANCE]));

    if(easycard_get_uint(&info[INFO_TOPUP_TIME], 4) != 0) {
        p = metroflip_card_view_add_page(view, "Last Top-up");
        easycard_add_time(view, p, "Time", &info[INFO_TOPUP_TIME], true);
        easycard_add_location(view, p, stations, &info[INFO_TOPUP_LOCATION]);
        easycard_add_money(view, p, "Amount", easycard_get_uint(&info[INFO_TOPUP_AMOUNT], 3));
        easycard_add_money(view, p, "Balance", easycard_get_int24(&info[INFO_TOPUP_BALANCE]));
        easycard_add_machine(view, p, &info[INFO_TOPUP_MACHINE]);
    }

    if(data->has_metro) {
        /* Rides and fares seem to count the current month only */
        const uint8_t* metro = data->metro;
        p = metroflip_card_view_add_page(view, "Metro Counter");
        easycard_add_number(view, p, "Rides", easycard_get_uint(&metro[METRO_RIDES], 2));
        easycard_add_money(view, p, "Fares", easycard_get_uint(&metro[METRO_FARES], 2));
        easycard_add_time(view, p, "Last exit", &metro[METRO_LAST_EXIT], true);
        easycard_add_station(view, p, stations, metro[METRO_STATION]);
    }

    for(uint8_t i = 0; i < data->history_count; i++) {
        easycard_add_history_page(view, stations, data->history[i]);
    }

    if(stations) {
        buffered_file_stream_close(stations);
        stream_free(stations);
    }
    furi_record_close(RECORD_STORAGE);

    /* No save: the card is read over live APDUs, there is no card image that
       could be stored and parsed again. */
    metroflip_card_view_show(app);
}

static void easycard_show_status(Metroflip* app, const char* status) {
    View* view = metroflip_card_view_alloc(app);
    metroflip_card_view_set_title(view, "EasyCard");
    uint8_t p = metroflip_card_view_add_page(view, "");
    metroflip_card_view_add_field(view, p, "Status", status, false);
    metroflip_card_view_show(app);
}

/* ── Plugin ── */

static void easycard_stop_poller(Metroflip* app) {
    if(app->poller) {
        nfc_poller_stop(app->poller);
        nfc_poller_free(app->poller);
        app->poller = NULL;
    }
    metroflip_app_blink_stop(app);
}

static void easycard_on_enter(Metroflip* app) {
    dolphin_deed(DolphinDeedNfcRead);

    if(app->data_loaded) {
        /* Not reachable today: the load scene never routes files here */
        app->poller = NULL;
        easycard_show_status(app, "Saved files not supported");
        return;
    }

    Popup* popup = app->popup;
    popup_set_icon(popup, 0, 3, &I_RFIDDolphinReceive_97x61);
    popup_set_header(popup, "EasyCard\nReading...\nDon't move", 68, 30, AlignLeft, AlignTop);
    view_dispatcher_switch_to_view(app->view_dispatcher, MetroflipViewPopup);

    easycard_retry_shown = false;
    app->poller = nfc_poller_alloc(app->nfc, NfcProtocolIso14443_4a);
    nfc_poller_start(app->poller, easycard_poller_callback, app);
    metroflip_app_blink_start(app);
}

static bool easycard_on_event(Metroflip* app, SceneManagerEvent event) {
    if(event.type != SceneManagerEventTypeCustom) return false;

    switch(event.event) {
    case MetroflipCustomEventPollerSuccess:
        easycard_stop_poller(app);
        easycard_show_card_view(app, &easycard_data);
        return true;
    case MetroflipCustomEventPollerFail:
        easycard_stop_poller(app);
        easycard_show_status(app, "Card info not readable");
        return true;
    case MetroflipCustomEventCardLost:
        popup_set_header(
            app->popup, "Card lost!\nHold it to\nthe back", 68, 30, AlignLeft, AlignTop);
        return true;
    default:
        return false;
    }
}

static void easycard_on_exit(Metroflip* app) {
    easycard_stop_poller(app);
    popup_reset(app->popup);
}

/* Actual implementation of app<>plugin interface */
static const MetroflipPlugin easycard_plugin = {
    .card_name = "EasyCard",
    .plugin_on_enter = easycard_on_enter,
    .plugin_on_event = easycard_on_event,
    .plugin_on_exit = easycard_on_exit,
};

/* Plugin descriptor to comply with basic plugin specification */
static const FlipperAppPluginDescriptor easycard_plugin_descriptor = {
    .appid = METROFLIP_SUPPORTED_CARD_PLUGIN_APP_ID,
    .ep_api_version = METROFLIP_SUPPORTED_CARD_PLUGIN_API_VERSION,
    .entry_point = &easycard_plugin,
};

/* Plugin entry point - must return a pointer to const descriptor  */
const FlipperAppPluginDescriptor* easycard_plugin_ep(void) {
    return &easycard_plugin_descriptor;
}
