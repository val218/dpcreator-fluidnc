#include "VFDProtocol.h"

#include "Spindles/VFDSpindle.h"
#include "MotionControl.h"  // mc_critical
#include "JobStops.h"
#include "Protocol.h"       // feedHoldEvent
#include "Modbus/ModbusBus.h"  // a bus shared with Modbus I/O modules

#include <freertos/task.h>
#include <freertos/queue.h>
#include <atomic>
#include <mutex>
#include <string>

namespace Spindles {
    namespace VFD {
        const int        VFD_RS485_BUF_SIZE = 127;
        const int        RESPONSE_WAIT_MS   = 100;                                    // how long to wait for a response
        const TickType_t response_ticks     = RESPONSE_WAIT_MS / portTICK_PERIOD_MS;  // in milliseconds between commands

        QueueHandle_t VFDProtocol::vfd_speed_queue   = nullptr;

        std::atomic<uint32_t> VFDProtocol::want_speed { 0 };
        std::atomic<bool>     VFDProtocol::speed_pending { false };
        std::atomic<uint8_t>  VFDProtocol::want_mode { uint8_t(SpindleState::Disable) };
        std::atomic<bool>     VFDProtocol::mode_critical { false };
        std::atomic<bool>     VFDProtocol::mode_pending { false };

        // Gap before the next send while more commands wait (instead of
        // poll_ms, which paces only the idle polling). Modbus RTU needs 3.5
        // character times of silence between frames (4 ms at 9600 baud); the
        // rest is room for the drive to act on the last write.
        const uint32_t COMMAND_GAP_MS = 20;
        TaskHandle_t  VFDProtocol::vfd_cmdTaskHandle = nullptr;

        // ---- what the task learns about the drive ($VFD/State)
        namespace {
            VFDSpindle*           active = nullptr;  // the spindle the task runs for
            std::mutex            health_lock;
            bool                  ever_ok      = false;
            uint32_t              fails_in_row = 0;
            uint32_t              error_count  = 0;
            std::atomic<uint32_t> last_rpm { 0 };
            std::string           last_why;
            bool                  warned = false;  // "not answering" was printed for this run of failures

            const uint32_t FAILS_FOR_DOWN  = 3;     // failed transactions in a row: not answering
            const uint32_t PRESENCE_POLL_MS = 1000;  // "are you there" when nothing else was sent for this long

            void transaction_done(bool ok, const std::string& why) {
                bool down = false, up = false;
                {
                    std::lock_guard<std::mutex> l(health_lock);
                    if (ok) {
                        ever_ok      = true;
                        fails_in_row = 0;
                        last_why.clear();
                        up     = warned;
                        warned = false;
                    } else {
                        ++error_count;
                        ++fails_in_row;
                        last_why = why;
                        if (fails_in_row >= FAILS_FOR_DOWN && !warned) {
                            warned = true;
                            down   = true;
                        }
                    }
                }
                // Logged outside the lock; once per change, to every channel
                if (down) {
                    log_warn("VFD not answering (" << why << ")");
                }
                if (up) {
                    log_info("VFD answering again");
                }
            }
        }

        bool VFDProtocol::health(Health& h) {
            if (!active) {
                return false;
            }
            h.name = active->name();
            h.id   = active->_modbus_id;
            h.rpm  = last_rpm;
            std::lock_guard<std::mutex> l(health_lock);
            h.answering = ever_ok && fails_in_row < FAILS_FOR_DOWN;
            h.errors    = error_count;
            h.last      = last_why;
            return true;
        }

        bool VFDProtocol::stands() {
            return active && active == spindle && active->measuresSpeed() && SpindleState(want_mode.load()) != SpindleState::Disable &&
                   last_rpm.load() < want_speed.load() / 2;
        }

        bool VFDProtocol::coming_up() { return active && active == spindle && active->_syncing; }

        bool VFDProtocol::lost() {
            if (!active || active != spindle || SpindleState(want_mode.load()) == SpindleState::Disable) {
                return false;
            }
            std::lock_guard<std::mutex> l(health_lock);
            return fails_in_row >= FAILS_FOR_DOWN;
        }

        void VFDProtocol::watch() {
            static bool     up_to_speed = false;  // it has turned at half its speed or more since M3
            static uint32_t slow_since  = 0;      // ms, 0: not slow
            const uint32_t  STAND_MS    = 3000;

            const uint32_t want = want_speed.load();
            if (!active || active != spindle || SpindleState(want_mode.load()) == SpindleState::Disable || want == 0) {
                up_to_speed = false;
                slow_since  = 0;
                return;
            }
            static uint32_t held_at = 0;  // the hold needs a moment to be taken: ask once
            const uint32_t  now     = xTaskGetTickCount() * portTICK_PERIOD_MS;
            if (held_at && now - held_at < 1000) {
                return;
            }
            const uint32_t is = last_rpm.load();
            if (is >= want / 2) {
                up_to_speed = true;
            }
            if (!state_is(State::Cycle) || active->_syncing || commands_waiting()) {
                slow_since = 0;
                return;
            }
            if (lost()) {
                // The drive runs on by itself: hold, and keep it turning. Resume
                // is refused until it answers (protocol_do_cycle_start).
                log_error(active->name() << ": the drive does not answer, job held. Check the RS485 cable, then Resume or Stop");
                held_at = now ? now : 1;
                protocol_send_event(&feedHoldEvent);
                Lift::request(Lift::Why::Fault);
                return;
            }
            if (!up_to_speed || is >= want / 10) {
                slow_since = 0;
                return;
            }
            if (!slow_since) {
                slow_since = now ? now : 1;
            } else if (now - slow_since >= STAND_MS) {
                // Tripped: also take the run command back. Resume starts it
                // again, waits for its speed, and ends in an alarm without it.
                slow_since = 0;
                log_error(active->name() << ": the spindle stands still while the job cuts, job held. Check the drive, then Resume or Stop");
                held_at = now ? now : 1;
                protocol_send_event(&feedHoldEvent);
                Lift::request(Lift::Why::Drive);
                protocol_send_event(&accessoryOverrideEvent, (void*)AccessoryOverride::SpindleStopOvr);
            }
        }

        Uart* VFDProtocol::uart() {
            return active ? active->_uart : nullptr;
        }

        void VFDProtocol::report_speed(VFDSpindle* spindle, uint32_t dev_speed) {
            last_rpm = dev_speed;
            if (spindle->_syncing) {
                xQueueSend(vfd_speed_queue, &dev_speed, 0);
            }
        }

        void VFDProtocol::reportParsingErrors(ModbusCommand cmd, uint8_t* rx_message, size_t read_length) {}
        bool VFDProtocol::checkRx(ModbusCommand cmd, uint8_t* rx_message, size_t read_length, VFDSpindle* instance, std::string& why) {
            if (read_length == 0) {
                why = "no response";
                if (instance->_debug > 1) {
                    log_info("RS485 No response");
                }
                return false;
            }
            if (rx_message[0] != instance->_modbus_id) {
                why = "other modbus device";
                log_info("RS485 received message from other modbus device");
                return false;
            }
            if (read_length >= 3 && (rx_message[1] & 0x80) && read_length != cmd.rx_length) {
                why = "exception " + std::to_string(int(rx_message[2]));
                log_info("RS485 exception " << int(rx_message[2]) << " to function " << int(rx_message[1] & 0x7f));
                return false;
            }
            if (read_length != cmd.rx_length) {
                why = "unexpected length " + std::to_string(int(read_length)) + "/" + std::to_string(int(cmd.rx_length));
                log_info("RS485 received message of unexpected length; expected:" << int(cmd.rx_length) << " got:" << int(read_length));
                return false;
            }

            auto crc16response = ModRTU_CRC(rx_message, cmd.rx_length - 2);
            if (rx_message[read_length - 1] != (crc16response & 0xFF00) >> 8 || rx_message[read_length - 2] != (crc16response & 0xFF)) {
                why = "crc";
                log_info("RS485 CRC check failed");
                return false;
            }
            return true;
        }

        // The communications task
        void VFDProtocol::vfd_cmd_task(void* pvParameters) {
            static int32_t pollidx      = -1;

            VFDSpindle*   instance = static_cast<VFDSpindle*>(pvParameters);
            auto          impl     = instance->detail_;
            auto&         uart     = *instance->_uart;
            ModbusCommand cmd;
            uint8_t       rx_message[VFD_RS485_MAX_MSG_SIZE];
            bool          safetyPollingEnabled = impl->safety_polling();
            uint32_t      last_sent            = 0;  // ms of the last transaction
            std::string   why;
            bool          stop_unanswered      = false;

            active = instance;

            for (; true; delay_ms(commands_waiting() ? COMMAND_GAP_MS : instance->_poll_ms)) {
                std::atomic_thread_fence(std::memory_order_seq_cst);  // read fence for settings
                response_parser parser   = nullptr;
                bool            presence = false;  // an "are you there" poll
                bool            is_stop  = false;  // this transaction switches the spindle off
                bool            is_speed = false;  // ... sets the speed

                // First check if we should ask the VFD for the speed parameters as part of the initialization.
                if (pollidx < 0) {
                    if ((parser = impl->initialization_sequence(pollidx, cmd, instance)) == nullptr) {
                        pollidx = 1;  // Done with initialization. Main sequence.
                    }
                }
                cmd.critical = false;

                if (parser == nullptr) {
                    // If we don't have a parser, waiting commands go first. A
                    // stop goes before anything else; otherwise the speed goes
                    // before the mode, so the drive starts at the new speed.
                    bool have_mode  = mode_pending.load();
                    bool stop_first = have_mode && SpindleState(want_mode.load()) == SpindleState::Disable;
                    if (!stop_first && speed_pending.exchange(false)) {
                        uint32_t speed = want_speed.load();
                        if (!impl->prepareSetSpeedCommand(speed, cmd, instance)) {
                            // prepareSetSpeedCommand() returns false if the drive is
                            // already at that speed: nothing to send.
                            continue;  // main loop
                        }
                        cmd.critical = speed == 0;
                        is_speed     = true;
                    } else if (have_mode && mode_pending.exchange(false)) {
                        bool critical = mode_critical.load();
                        auto mode     = SpindleState(want_mode.load());
                        is_stop       = mode == SpindleState::Disable;
                        if (!impl->prepareSetModeCommand(mode, cmd, instance)) {
                            continue;  // main loop
                        }
                        cmd.critical = critical;
                    } else {
                        // We do not have a parser and there is nothing in the queue, so we cycle
                        // through the set of periodic queries.

                        // We poll in a cycle. Note that the switch will fall through unless we encounter a hit.
                        // The weakest form here is 'get_status_ok' which should be implemented if the rest fails.
                        if (instance->_syncing) {
                            parser = impl->get_current_speed(cmd);
                        } else if (safetyPollingEnabled) {
                            switch (pollidx) {
                                case 1:
                                    parser = impl->get_current_speed(cmd);
                                    if (parser) {
                                        pollidx = 2;
                                        break;
                                    }
                                    // fall through if get_current_speed did not return a parser
                                    [[fallthrough]];
                                case 2:
                                    parser = impl->get_current_direction(cmd);
                                    if (parser) {
                                        pollidx = 3;
                                        break;
                                    }
                                    // fall through if get_current_direction did not return a parser
                                    [[fallthrough]];
                                case 3:
                                default:
                                    parser  = impl->get_status_ok(cmd);
                                    pollidx = 1;

                                    // we could complete this in case parser == nullptr with some ifs, but let's
                                    // just keep it easy and wait an iteration.
                                    break;
                            }
                        }

                        // Nothing else to send for a while: ask for the speed as an
                        // "are you there" ($VFD/State), whether or not safety_polling
                        // is on (that only decides whether a failure stops the spindle).
                        // The answer reaches the speed sync only while it waits.
                        if (parser == nullptr && impl->use_speed_feedback() &&
                            uint32_t(xTaskGetTickCount() * portTICK_PERIOD_MS) - last_sent >= PRESENCE_POLL_MS) {
                            parser   = impl->get_current_speed(cmd);
                            presence = parser != nullptr;
                        }

                        // If we have no parser, that means get_status_ok is not implemented (and we have
                        // nothing resting in our queue). Let's fall back on a simple continue.
                        if (parser == nullptr) {
                            continue;  // main loop
                        }
                    }
                }

                // At this point cmd has been filled with a command block
                // Fill in the fields that are the same for all protocol variants
                cmd.msg[0] = instance->_modbus_id;

                // Grabbed the command. Add the CRC16 checksum:
                auto crc16               = ModRTU_CRC(cmd.msg, cmd.tx_length);
                cmd.msg[cmd.tx_length++] = (crc16 & 0xFF);
                cmd.msg[cmd.tx_length++] = (crc16 & 0xFF00) >> 8;
                cmd.rx_length += 2;

                // Assume for the worst, and retry...
                size_t retry_count = 0;
                for (; retry_count < instance->_retries; ++retry_count) {
                    if (instance->_debug > 2) {
                        hex_msg(cmd.msg, "RS485 Tx: ", cmd.tx_length);
                    }

                    // With a modbus_bus: on this UART, hold the bus for the
                    // request and its answer so an I/O module's poll can't
                    // interleave; without one, nothing changes.
                    // Without one, the lock still keeps $Modbus/... commands off the
                    // wire meanwhile.
                    std::recursive_mutex& bus_lock = Modbus::Bus::uart_lock(&uart);
                    bus_lock.lock();

                    // Flush the UART and write the data:
                    uart.flushRx();
                    uart.write(cmd.msg, cmd.tx_length);
                    uart.flushTxTimed(response_ticks);

                    // Read the response
                    size_t read_length  = 0;
                    size_t current_read = uart.timedReadBytes(rx_message, cmd.rx_length, response_ticks);
                    read_length += current_read;
                    bus_lock.unlock();

                    // Apparently some Huanyang report modbus errors in the correct way
                    // and others do not.  Check for the condition and truncate the first byte.
                    if (read_length > 0 && instance->_modbus_id != 0 && rx_message[0] == 0) {
                        log_debug("Huanyang workaround");
                        memmove(rx_message + 1, rx_message, read_length - 1);
                    }

                    if (instance->_debug > 2) {
                        hex_msg(rx_message, "RS485 Rx: ", read_length);
                    }

                    if (checkRx(cmd, rx_message, read_length, instance, why)) {
                        // The response is well-formed

                        // Parse it if we have a parser
                        if (parser != nullptr) {
                            if (parser(rx_message, instance, impl)) {
                                // If we're initializing, move to the next initialization command:
                                if (pollidx < 0) {
                                    --pollidx;
                                }
                            } else if (!presence) {
                                log_debug("Parse Failed");

                                // Restart the init sequence
                                pollidx = -1;
                            }
                        }
                        retry_count = instance->_retries + 1;  // stop retry'ing
                        transaction_done(true, why);
                    } else {
                        // Wait a bit before we retry.
                        delay_ms(instance->_poll_ms);

#ifdef DEBUG_TASK_STACK
                        static UBaseType_t uxHighWaterMark = 0;
                        reportTaskStackSize(uxHighWaterMark);
#endif
                    }
                }

                last_sent = xTaskGetTickCount() * portTICK_PERIOD_MS;
                if (retry_count == instance->_retries) {
                    transaction_done(false, why);
                    // The drive did not take the command. A stop is asked for
                    // again until it answers: it used to be given up, and with
                    // the RS485 cable back the spindle ran on at full speed
                    // while the R3 took it for stopped and sent no second M5.
                    // A start is never repeated: nothing may start to turn
                    // because a cable is plugged in. A newer request wins.
                    if (is_stop) {
                        if (!stop_unanswered) {
                            stop_unanswered = true;
                            log_error("The spindle did not answer the STOP (" << why << ") - it may still turn; the R3 keeps asking");
                        }
                        mode_pending.store(true);  // want_mode: this stop, or what was asked for since
                    }
                    if (is_speed && !speed_pending.load()) {
                        instance->_current_dev_speed = -1;  // unknown: the next S is sent even if it is the same
                    }
                } else if (is_stop && stop_unanswered) {
                    stop_unanswered = false;
                    log_info("The spindle answered the STOP");
                }

#if 0
                if (retry_count == instance->_retries) {
                    if (!unresponsive) {
                        log_info("VFD RS485 Unresponsive");
                        unresponsive = true;
                        pollidx      = -1;
                    }
                    if (cmd.critical) {
                        mc_critical(ExecAlarm::SpindleControl);
                        log_error("Critical VFD RS485 Unresponsive");
                    }
                }
#endif
            }
        }

        bool VFDProtocol::prepareSetModeCommand(SpindleState mode, ModbusCommand& data, VFDSpindle* spindle) {
            // Do variant-specific command preparation
            direction_command(mode, data);

            spindle->_current_state = mode;
            return true;
        }

        bool VFDProtocol::prepareSetSpeedCommand(uint32_t speed, ModbusCommand& data, VFDSpindle* spindle) {
            if (speed == spindle->_current_dev_speed) {  // prevent setting same speed twice
                return false;
            }
            spindle->_current_dev_speed = speed;

            // Do variant-specific command preparation
            set_speed_command(speed, data);

            return true;
        }

        // Calculate the CRC on all of the byte except the last 2
        // It then added the CRC to those last 2 bytes
        // full_msg_len This is the length of the message including the 2 crc bytes
        // Source: https://ctlsys.com/support/how_to_compute_the_modbus_rtu_message_crc/
        uint16_t VFDProtocol::ModRTU_CRC(uint8_t* buf, size_t msg_len) {
            uint16_t crc = 0xFFFF;
            for (size_t pos = 0; pos < msg_len; pos++) {
                crc ^= uint16_t(buf[pos]);  // XOR byte into least sig. byte of crc.

                for (size_t i = 8; i != 0; i--) {  // Loop over each bit
                    if ((crc & 0x0001) != 0) {     // If the LSB is set
                        crc >>= 1;                 // Shift right and XOR 0xA001
                        crc ^= 0xA001;
                    } else {        // Else LSB is not set
                        crc >>= 1;  // Just shift right
                    }
                }
            }

            return crc;
        }
    }
}
