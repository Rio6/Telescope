// implements https://inter-static.skywatcher.com/downloads/skywatcher_motor_controller_command_set.pdf
#include "synscan.h"
#include "stepper.h"
#include "wifi.h"

#include <esp_log.h>
#include <freertos/queue.h>
#include <stdint.h>
#include <string.h>

typedef enum {
   SS_ERR_UNKNOWN_COMMAND = 0,
   SS_ERR_COMMAND_LENGTH,
   SS_ERR_NOT_STOPPED,
   SS_ERR_INVAID_CHAR,
   SS_ERR_NOT_INIT,
   SS_ERR_SLEEPING,
   SS_OK,
} ss_error_E;

static void ss_parse(ss_parser_S *parser, uint8_t byte);
static uint32_t ss_get_payload(ss_parser_S *parser);
static void ss_construct_resp(ss_parser_S *parser, ss_error_E error, uint32_t payload, size_t plen);
static stepper_E ss_get_stepper(ss_parser_S *parser, bool start);
static bool ss_check_command(ss_parser_S *parser, uint8_t max_chan, uint8_t expected_len, bool check_busy);
static uint8_t hexify(uint8_t num);
static uint8_t unhexify(uint8_t hex);

size_t ss_handle_byte(ss_parser_S *parser, uint8_t byte) {
   if(parser->status != SS_PARSED) ss_parse(parser, byte);
   if(parser->status != SS_PARSED) return 0;

   // handle command
   switch(parser->header) {
      case '+': { // AT command
         size_t resp_len = 0;

         if(memcmp(parser->payload, "LOG=", 4) == 0) {
            esp_log_level_t log_level = *(parser->payload+4) - '0';
            if(log_level > ESP_LOG_VERBOSE) {
               log_level = ESP_LOG_VERBOSE;
            }
            esp_log_level_set("*", log_level);
            memcpy(parser->data, "OK\r\n", 4);
            resp_len = 4;
         } else {
            resp_len = wifi_command(parser->data, parser->plen+1, sizeof(parser->data));
         }

         if(resp_len) {
            parser->plen = resp_len-1;
         } else {
            memcpy(parser->data, "FAIL\r", 5);
            parser->plen = 4;
         }
         break;
      }

      case 'F': // initialization done
         if(!ss_check_command(parser, 3, 0, false)) break;
         ss_construct_resp(parser, SS_OK, 0, 0);
         break;

      case 'e': // inquire motor board version
         if(!ss_check_command(parser, 3, 0, false)) break;
         ss_construct_resp(parser, SS_OK, 0x000003, 6); // 3.0
         break;

      case 'a': { // inquire counts per revolution
         if(!ss_check_command(parser, 2, 0, false)) break;
         uint32_t cpr = stepper_cpr(ss_get_stepper(parser, true));
         ss_construct_resp(parser, SS_OK, cpr, 6);
         break;
      }

      case 'f': { // inquire status
         if(!ss_check_command(parser, 2, 0, false)) break;
         stepper_E stepper   = ss_get_stepper(parser, true);

         stepper_mode_E mode   = stepper_get_mode(stepper);
         stepper_speed_E speed = stepper_get_speed(stepper);
         stepper_dir_E  dir    = stepper_get_dir(stepper);
         bool busy             = stepper_busy(stepper);

         uint16_t status = (busy  << 0)
                         | (mode  << 4)
                         | (dir   << 5)
                         | (speed << 6)
                         | (1     << 12); // init done

         ss_construct_resp(parser, SS_OK, status, 4);
         break;
      }

      case 'b': // inquire timer frequency
         if(!ss_check_command(parser, 3, 0, false)) break;
         ss_construct_resp(parser, SS_OK, STEPPER_FREQ, 6);
         break;

      case 'E': { // set position
         if(!ss_check_command(parser, 2, 6, true)) break;
         ss_error_E error = SS_OK;
         uint32_t count = ss_get_payload(parser);
         for(stepper_E stepper = ss_get_stepper(parser, true); stepper != ss_get_stepper(parser, false); stepper++) {
            stepper_set_count(stepper, count - 0x800000);
         }
         ss_construct_resp(parser, error, 0, 0);
         break;
      }

      case 'G': { // set motion mode
         if(!ss_check_command(parser, 3, 2, true)) break;
         ss_error_E error = SS_OK;
         uint32_t payload = ss_get_payload(parser);

         stepper_dir_E dir     = payload >> 0 & 1;
         stepper_mode_E mode   = payload >> 4 & 1;
         stepper_speed_E speed = payload >> 5 & 1;
         if(mode == STEPPER_GOTO) speed ^= 1;

         for(stepper_E stepper = ss_get_stepper(parser, true); stepper != ss_get_stepper(parser, false); stepper++) {
            stepper_set_mode(stepper, mode, speed, dir);
         }
         ss_construct_resp(parser, error, 0, 0);
         break;
      }

      case 'S': { // set goto target
         if(!ss_check_command(parser, 2, 6, true)) break;
         ss_error_E error = SS_OK;
         uint32_t target = ss_get_payload(parser);
         for(stepper_E stepper = ss_get_stepper(parser, true); stepper != ss_get_stepper(parser, false); stepper++) {
            stepper_set_target(stepper, target - 0x800000);
         }
         ss_construct_resp(parser, error, 0, 0);
         break;
      }

      case 'H': { // set goto target increment
         if(!ss_check_command(parser, 3, 6, true)) break;
         ss_error_E error = SS_OK;
         uint32_t increment = ss_get_payload(parser);
         for(stepper_E stepper = ss_get_stepper(parser, true); stepper != ss_get_stepper(parser, false); stepper++) {
            uint32_t count = stepper_get_count(stepper);
            stepper_set_target(stepper, stepper_get_dir(stepper) == STEPPER_CCW ? count - increment : count + increment);
         }
         ss_construct_resp(parser, error, 0, 0);
         break;
      }

      case 'I': { // set step period (T1)
         if(!ss_check_command(parser, 3, 6, false)) break;
         uint32_t period = ss_get_payload(parser);
         for(stepper_E stepper = ss_get_stepper(parser, true); stepper != ss_get_stepper(parser, false); stepper++) {
            stepper_set_period(stepper, period);
         }
         ss_construct_resp(parser, SS_OK, 0, 0);
         break;
      }

      case 'J': // start motion
         if(!ss_check_command(parser, 3, 0, true)) break;
         for(stepper_E stepper = ss_get_stepper(parser, true); stepper != ss_get_stepper(parser, false); stepper++) {
            stepper_start(stepper);
         }
         ss_construct_resp(parser, SS_OK, 0, 0);
         break;

      case 'K': // stop motion, applies brake steps
         if(!ss_check_command(parser, 3, 0, false)) break;
         for(stepper_E stepper = ss_get_stepper(parser, true); stepper != ss_get_stepper(parser, false); stepper++) {
            stepper_stop(stepper);
         }
         ss_construct_resp(parser, SS_OK, 0, 0);
         break;

      case 'L': // instant stop
         if(!ss_check_command(parser, 3, 0, false)) break;
         for(stepper_E stepper = ss_get_stepper(parser, true); stepper != ss_get_stepper(parser, false); stepper++) {
            stepper_stop_instant(stepper);
         }
         ss_construct_resp(parser, SS_OK, 0, 0);
         break;

      case 'h': { // inquire goto target
         if(!ss_check_command(parser, 2, 0, false)) break;
         uint32_t target = stepper_get_target(ss_get_stepper(parser, true));
         ss_construct_resp(parser, SS_OK, target + 0x800000, 6);
         break;
      }

      case 'i': { // inquire step period
         if(!ss_check_command(parser, 2, 0, false)) break;
         uint32_t target = stepper_get_period(ss_get_stepper(parser, true));
         ss_construct_resp(parser, SS_OK, target, 6);
         break;
      }

      case 'j':    // inquire position
      case 'D':  { // inquire axis position, not sure what the difference is
         if(!ss_check_command(parser, 2, 0, false)) break;
         uint32_t count = stepper_get_count(ss_get_stepper(parser, true));
         ss_construct_resp(parser, SS_OK, count + 0x800000, 6);
         break;
      }

      case 'g': // inquire high speed ratio
         if(!ss_check_command(parser, 2, 0, false)) break;
         ss_construct_resp(parser, SS_OK, STEPPER_FAST_RATIO, 2);
         break;

      // not implemented
      case 'M': // set brake point increment
         if(!ss_check_command(parser, 3, 6, false)) break;
         ss_construct_resp(parser, SS_OK, 0, 0);
         break;

      case 'O': // aux switch
         if(!ss_check_command(parser, 3, 1, false)) break;
         ss_construct_resp(parser, SS_OK, 0, 0);
         break;

      case 'P': // set autoguide speed
         if(!ss_check_command(parser, 3, 1, false)) break;
         ss_construct_resp(parser, SS_OK, 0, 0);
         break;

      default:
         ss_construct_resp(parser, SS_ERR_UNKNOWN_COMMAND, 0, 0);
         break;
   }
   #undef SS_CHECK

   parser->status = SS_IDLE;
   parser->channel = 0;

   return parser->plen + 1;
}

static void ss_parse(ss_parser_S *parser, uint8_t byte) {
   switch(parser->status) {
      case SS_PARSED:
         return;

      case SS_IDLE:
         if(byte == ':') { // start of command
            parser->plen = 0;
            parser->header = 0;
            parser->channel = 0;
            parser->status = SS_PARSING;
            break;
         }

         if(byte == '+') { // AT commands
            parser->plen = 0;
            parser->header = '+';
            parser->channel = 3; // arbitrary
            parser->status = SS_PARSING;
            break;
         }

         break;

      case SS_PARSING:
         if(byte == '\r' || byte == '\n') { // end of command
            parser->status = SS_PARSED;
            break;
         }

         if(parser->header == 0) { // header
            parser->header = byte;
            break;
         }

         if(parser->channel == 0) { // channel
            parser->channel = unhexify(byte);
            break;
         }

         // data
         parser->payload[parser->plen++] = byte;
         break;
   }

   // better lose data than overflow buffer
   if(parser->plen >= sizeof(parser->payload)) {
      parser->plen = 0;
   }
}

static uint32_t ss_get_payload(ss_parser_S *parser) {
   uint32_t num = 0;
   for(int i = parser->plen-1; i > 0; i-=2) {
      num = (num << 8)
         | unhexify(parser->payload[i-1]) << 4
         | unhexify(parser->payload[i]);
   }
   return num;
}

static void ss_construct_resp(ss_parser_S *parser, ss_error_E error, uint32_t payload, size_t plen) {
   if(error != SS_OK) {
      parser->header = '!';
      parser->payload[0] = '0' + error;
      parser->payload[1] = '\r';
      parser->plen = 2;
   } else {
      if(plen > 6) plen = 6;
      parser->header = '=';
      parser->plen = 0;
      while(parser->plen+1 < plen) {
         parser->payload[parser->plen++] = hexify((payload >> 4) & 0xF);
         parser->payload[parser->plen++] = hexify(payload & 0xF);
         payload >>= 8;
      }
      parser->payload[parser->plen++] = '\r';
   }
}

static stepper_E ss_get_stepper(ss_parser_S *parser, bool start) {
   if(start) {
      if(parser->channel == 2)
         return STEPPER_DE;
      return STEPPER_RA;
   } else {
      if(parser->channel == 1)
         return STEPPER_DE;
      return STEPPER_COUNT;
   }
}

static bool ss_check_command(ss_parser_S *parser, uint8_t max_chan, uint8_t expected_len, bool check_busy) {
   if(parser->channel <= 0 || parser->channel > max_chan || parser->plen != expected_len) {
      ss_construct_resp(parser, SS_ERR_COMMAND_LENGTH, 0, 0);
      return false;
   }
   if(check_busy) {
      for(stepper_E stepper = ss_get_stepper(parser, true); stepper != ss_get_stepper(parser, false); stepper++) {
         if(stepper_busy(stepper)) {
            ss_construct_resp(parser, SS_ERR_NOT_STOPPED, 0, 0);
            return false;
         }
      }
   }
   return true;
}

static uint8_t hexify(uint8_t num) {
   num = num % 16;
   if(num < 10) {
      return num + '0';
   }
   return num - 10 + 'A';
}

static uint8_t unhexify(uint8_t hex) {
   if('0' <= hex && hex <= '9') {
      return hex - '0';
   }
   if('a' <= hex && hex <= 'f') {
      return hex - 'a' + 10;
   }
   if('A' <= hex && hex <= 'F') {
      return hex - 'A' + 10;
   }
   return 0;
}
