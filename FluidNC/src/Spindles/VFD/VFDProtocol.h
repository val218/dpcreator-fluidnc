#pragma once

#include <atomic>

#include <cstdint>
#include <string>
#include "Spindles/Spindle.h"

class Uart;

namespace Spindles {
    class VFDSpindle;

    namespace VFD {
        // VFDProtocol resides in a separate class because it doesn't need to be in IRAM. This contains all the
        // VFD specific code, which is called from a separate task.
        class VFDProtocol {
        public:
            using response_parser = bool (*)(const uint8_t* response, VFDSpindle* spindle, VFDProtocol* detail);

            static const int VFD_RS485_MAX_MSG_SIZE = 16;  // more than enough for a modbus message

            struct ModbusCommand {
                bool critical;  // TODO SdB: change into `uint8_t critical : 1;`: We want more flags...

                uint8_t tx_length;
                uint8_t rx_length;
                uint8_t msg[VFD_RS485_MAX_MSG_SIZE];
            };
            virtual void group(Configuration::HandlerBase& handler) {};
            virtual void afterParse() {};

        protected:
            // Whether this protocol can report real spindle speed back (e.g. via a
            // Modbus get_rpm_cmd), letting VFDSpindle poll for confirmed speed instead
            // of blindly waiting out spinup_ms/spindown_ms. False by default -- most
            // protocols have no such feedback.
            virtual bool use_speed_feedback() const { return false; }

            // Commands:
            virtual void direction_command(SpindleState mode, ModbusCommand& data) = 0;
            virtual void set_speed_command(uint32_t rpm, ModbusCommand& data)      = 0;

            // Commands that return the status. Returns nullptr if unavailable by this VFD (default):

            virtual response_parser initialization_sequence(int index, ModbusCommand& data, VFDSpindle* vfd) { return nullptr; }
            virtual response_parser get_current_speed(ModbusCommand& data) { return nullptr; }
            virtual response_parser get_current_direction(ModbusCommand& data) { return nullptr; }
            virtual response_parser get_status_ok(ModbusCommand& data) = 0;
            virtual bool            safety_polling() const { return true; }

        private:
            friend class Spindles::VFDSpindle;  // For ISR related things.

            // What the spindle wants the drive to do, newest wins. These are
            // states, not events: the drive only has to end up at the last
            // speed and the last mode asked for, so a newer request replaces
            // one that is still waiting instead of queueing behind it. Nothing
            // can overflow and nothing is ever dropped - least of all a stop.
            // (A 10-entry queue used to fill while the task waited poll_ms
            // between sends, and then threw the newest command away.)
            // Written by the protocol task and the step ISR (speed only), read
            // by the VFD task; value first, then the flag, so a set flag
            // always has its value. Plain 32-bit atomics: lock-free on the S3,
            // safe from the ISR.
            static std::atomic<uint32_t> want_speed;
            static std::atomic<bool>     speed_pending;
            static std::atomic<uint8_t>  want_mode;  // a SpindleState
            static std::atomic<bool>     mode_critical;
            static std::atomic<bool>     mode_pending;

            static void request_speed(uint32_t dev_speed) {
                want_speed.store(dev_speed);
                speed_pending.store(true);
            }
            static void request_mode(SpindleState mode, bool critical) {
                want_mode.store(uint8_t(mode));
                mode_critical.store(critical);
                mode_pending.store(true);
            }

            // Careful observers will notice that these *shouldn't* be static, but they are. The reason is
            // hard to track down. In the spindle class, you can find:
            //
            // 'virtual void init() = 0;  // not in constructor because this also gets called when $$ settings change'
            //
            // With init being called multiple times, static suddenly makes more sense - especially since there is
            // no de-init. Oh well...

            static TaskHandle_t  vfd_cmdTaskHandle;
            static void          vfd_cmd_task(void* pvParameters);

            static uint16_t ModRTU_CRC(uint8_t* buf, size_t msg_len);
            bool            prepareSetModeCommand(SpindleState mode, ModbusCommand& data, VFDSpindle* spindle);
            bool            prepareSetSpeedCommand(uint32_t speed, ModbusCommand& data, VFDSpindle* spindle);

            static void reportParsingErrors(ModbusCommand cmd, uint8_t* rx_message, size_t read_length);
            static bool checkRx(ModbusCommand cmd, uint8_t* rx_message, size_t read_length, VFDSpindle* spindle, std::string& why);

        public:
            static QueueHandle_t vfd_speed_queue;

            // True while VFD commands wait to be sent (a shared Modbus bus lets them go first).
            static bool commands_waiting() { return speed_pending.load() || mode_pending.load(); }

            // What the VFD task has learned about the drive ($VFD/State).
            struct Health {
                std::string name;              // the spindle's config section
                uint8_t     id        = 0;     // modbus_id
                bool        answering = false; // a good answer, and fewer than 3 failed transactions in a row since
                uint32_t    rpm       = 0;     // last speed the drive reported
                uint32_t    errors    = 0;     // failed transactions since boot
                std::string last;              // why the last one failed; empty when fine
            };
            static bool  health(Health& h);  // false: no VFD spindle
            static Uart* uart();             // the VFD's UART, or nullptr

            // Polling task: the spindle in use stopped answering, or stands
            // still, while a job cuts: feed hold (T-r3-034 f).
            static void watch();
            static bool lost();        // it runs and does not answer: no resume
            static bool stands();      // it should turn and reports less than half the speed
            static bool coming_up();   // somebody waits for its speed right now

            // A protocol's speed parser hands the drive's speed here. The
            // spindle's speed sync gets it only while it waits for it, so
            // answers to the "are you there" polls never queue up as stale
            // speeds for the next sync.
            static void report_speed(VFDSpindle* spindle, uint32_t dev_speed);

            VFDProtocol() {}
            VFDProtocol(const VFDProtocol&)            = delete;
            VFDProtocol(VFDProtocol&&)                 = delete;
            VFDProtocol& operator=(const VFDProtocol&) = delete;
            VFDProtocol& operator=(VFDProtocol&&)      = delete;
        };
    }
}
