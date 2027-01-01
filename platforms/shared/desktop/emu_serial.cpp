/*
 * Geardox - MS-DOS PC/AT Emulator
 * Copyright (C) 2026  Ignacio Sanchez

 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * any later version.

 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.

 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see http://www.gnu.org/licenses/
 *
 */

#define EMU_SERIAL_IMPORT
#include "emu_serial.h"
#include <SDL3/SDL.h>
#include "config.h"
#include "emu.h"
#include "gui_notifications.h"
#include "rewind.h"
#include "serial_queue.h"
#include "system/scheduler.h"
#include "system/serial_ports.h"

static const u64 k_emu_serial_busy_ms = 2000;
static const u8 k_emu_serial_ready = k_serial_cable_cts | k_serial_cable_dsr | k_serial_cable_dcd;

struct Emu_Serial_Port
{
    SerialQueue* queue;
    std::string command_line;
    std::string device;
    bool automatic;
    bool wanted;
    bool restart;
    bool opened;
    u64 traffic;
    bool format_notified;
    bool dropped_notified;
    Serial_Device_Error error;
};

static Emu_Serial_Port serial_ports[SERIAL_PORTS];
static bool serial_busy = false;
static bool serial_rewinding = false;

static void update_port(int index);
static void update_queue(int index, bool rewind);
static void start(int index);
static void stop(int index);
static void take_device(int index, const char* device);
static void fail(int index, Serial_Device_Error error, bool lost);
static void check_automatic(int index);
static void check_status(int index, const Serial_Queue_Status& status);
static const char* get_error_text(Serial_Device_Error error);
static std::string get_short_name(const char* device);
static void format_to_text(const SerialDevice::Format& format, char* text, int size);

void emu_serial_init(void)
{
    for (int i = 0; i < SERIAL_PORTS; i++)
    {
        Emu_Serial_Port* port = &serial_ports[i];
        port->queue = NULL;
        port->wanted = !port->command_line.empty();
        port->automatic = !port->wanted && emu_host_audio_enabled && !config_serial.device[i].empty();
        port->restart = false;
        port->opened = false;
        port->traffic = 0;
        port->format_notified = false;
        port->dropped_notified = false;
        port->error = SERIAL_DEVICE_OK;
    }

    for (int i = 0; i < SERIAL_PORTS; i++)
    {
        for (int other = 0; other < SERIAL_PORTS; other++)
        {
            if (serial_ports[i].automatic && !serial_ports[other].command_line.empty() &&
                SerialDevice::IsSameDevice(config_serial.device[i].c_str(), serial_ports[other].command_line.c_str()))
                serial_ports[i].automatic = false;
        }
    }
}

void emu_serial_destroy(void)
{
    for (int i = 0; i < SERIAL_PORTS; i++)
        stop(i);
}

void emu_serial_update(void)
{
    u64 now = SDL_GetTicks();
    bool rewinding = rewind_is_active();
    bool rewind = rewinding && !serial_rewinding;
    serial_rewinding = rewinding;
    serial_busy = false;

    for (int i = 0; i < SERIAL_PORTS; i++)
    {
        update_port(i);
        update_queue(i, rewind);
        Serial_Queue_Status status;

        if (!emu_serial_is_attached(i) || !emu_serial_get_status(i, &status))
            continue;

        if (status.break_active || (status.output_waiting > 0) ||
            ((serial_ports[i].traffic != 0) && ((now - serial_ports[i].traffic) < k_emu_serial_busy_ms)))
            serial_busy = true;
    }
}

void emu_serial_begin_frame(void)
{
    GeardoxCore* core = emu_get_core();
    SerialPorts* ports = core->GetSerialPorts();

    for (int i = 0; i < SERIAL_PORTS; i++)
    {
        Emu_Serial_Port* port = &serial_ports[i];

        if (!emu_serial_is_attached(i))
            continue;

        update_queue(i, false);
        Serial_Queue_Status status;
        port->queue->GetStatus(&status);
        bool ready = !status.has_lines || (config_serial.lines[i] == config_SerialLines_Ready);
        u8 inputs = ready ? k_emu_serial_ready : status.inputs;

        if (inputs != ports->GetCable(i)->GetInputs())
            port->traffic = SDL_GetTicks();

        ports->SetCableInputs(i, inputs);

        u8 data[SERIAL_CABLE_RECEIVE_SIZE];
        u32 waiting = 0;
        u32 size = port->queue->Receive(data, ports->GetCable(i)->GetReceiveRoom(), &waiting);
        ports->ReceiveCable(i, data, size, waiting, core->GetScheduler()->GetClocks());

        if (size > 0)
            port->traffic = SDL_GetTicks();
    }
}

void emu_serial_end_frame(void)
{
    GeardoxCore* core = emu_get_core();
    SerialPorts* ports = core->GetSerialPorts();
    ports->FlushCables(core->GetScheduler()->GetClocks());

    for (int i = 0; i < SERIAL_PORTS; i++)
    {
        Emu_Serial_Port* port = &serial_ports[i];

        if (!emu_serial_is_attached(i))
            continue;

        SerialCable::SerialCable_Record record;
        bool any = false;

        while (ports->GetCable(i)->TakeRecord(&record))
        {
            u64 time = (record.clocks / GDOX_MACHINE_CLOCK_RATE) * SDL_NS_PER_SECOND +
                ((record.clocks % GDOX_MACHINE_CLOCK_RATE) * SDL_NS_PER_SECOND) / GDOX_MACHINE_CLOCK_RATE;
            port->queue->Push(record, time);
            any = true;
        }

        if (any)
        {
            port->traffic = SDL_GetTicks();
            port->queue->Wake();
        }
    }
}

void emu_serial_set_command_line(int port, const char* device)
{
    serial_ports[port].command_line = device;
}

void emu_serial_set_device(int port, const char* device)
{
    if (device[0] != 0)
        take_device(port, device);

    config_serial.device[port] = device;
    serial_ports[port].command_line.clear();
    serial_ports[port].automatic = false;
    serial_ports[port].restart = true;
    serial_ports[port].wanted = device[0] != 0;
    serial_ports[port].error = SERIAL_DEVICE_OK;
}

void emu_serial_connect(int port)
{
    serial_ports[port].automatic = false;
    serial_ports[port].restart = true;
    serial_ports[port].wanted = emu_serial_get_device(port)[0] != 0;
    serial_ports[port].error = SERIAL_DEVICE_OK;
}

void emu_serial_disconnect(int port)
{
    serial_ports[port].automatic = false;
    serial_ports[port].restart = true;
    serial_ports[port].wanted = false;
    serial_ports[port].error = SERIAL_DEVICE_OK;
}

const char* emu_serial_get_device(int port)
{
    return serial_ports[port].command_line.empty() ? config_serial.device[port].c_str() :
        serial_ports[port].command_line.c_str();
}

bool emu_serial_is_waiting(int port)
{
    return serial_ports[port].wanted || serial_ports[port].automatic;
}

bool emu_serial_is_attached(int port)
{
    return IsValidPointer(serial_ports[port].queue) && serial_ports[port].opened;
}

bool emu_serial_is_active(void)
{
    for (int i = 0; i < SERIAL_PORTS; i++)
    {
        if (emu_serial_is_attached(i))
            return true;
    }

    return false;
}

bool emu_serial_is_busy(void)
{
    return serial_busy;
}

bool emu_serial_get_status(int port, Serial_Queue_Status* status)
{
    if (!IsValidPointer(serial_ports[port].queue))
        return false;

    serial_ports[port].queue->GetStatus(status);
    return true;
}

void emu_serial_get_status_text(int port, char* text, int size)
{
    Serial_Queue_Status status;

    if (emu_serial_get_status(port, &status))
    {
        if (status.state == SERIAL_QUEUE_OPEN)
        {
            char wanted[32] = "";
            char applied[32] = "";

            if (status.configured)
            {
                format_to_text(status.wanted, wanted, sizeof(wanted));
                format_to_text(status.applied, applied, sizeof(applied));
            }

            if (status.format_refused && (status.applied.baud == 0))
                snprintf(text, size, "Connected, %s not supported", wanted);
            else if (status.format_refused)
                snprintf(text, size, "Connected, %s not supported, using %s", wanted, applied);
            else
                snprintf(text, size, "Connected%s%s", wanted[0] != 0 ? ", " : "", wanted);
        }
        else
            snprintf(text, size, "Connecting");
    }
    else if (serial_ports[port].error != SERIAL_DEVICE_OK)
        snprintf(text, size, "%s", get_error_text(serial_ports[port].error));
    else if (emu_serial_is_waiting(port))
        snprintf(text, size, emu_get_core()->GetSerialPorts()->IsPortFree(port) ? "Connects when the machine starts" :
            "Connects when the port is free");
    else
        snprintf(text, size, "Not connected");
}

static void update_port(int index)
{
    Emu_Serial_Port* port = &serial_ports[index];

    if (port->restart)
    {
        port->restart = false;
        stop(index);
    }

    if (emu_is_empty() || !emu_get_core()->GetSerialPorts()->IsPortFree(index))
    {
        stop(index);
        return;
    }

    if (port->automatic)
        check_automatic(index);

    if (!IsValidPointer(port->queue))
    {
        if (port->wanted)
            start(index);

        return;
    }

    Serial_Queue_Status status;
    port->queue->GetStatus(&status);

    if (status.state == SERIAL_QUEUE_FAILED)
        fail(index, status.error, false);
    else if (status.state == SERIAL_QUEUE_LOST)
        fail(index, status.error, true);
    else if (status.state == SERIAL_QUEUE_OPEN)
        check_status(index, status);
}

static void update_queue(int index, bool rewind)
{
    if (!emu_serial_is_attached(index))
        return;

    SerialCable* cable = emu_get_core()->GetSerialPorts()->GetCable(index);

    if (cable->TakeRestart())
        serial_ports[index].queue->Clear();
    else if (rewind)
    {
        serial_ports[index].queue->Clear();
        cable->Resend();
    }
    else if (cable->TakeReset())
        serial_ports[index].queue->ClearInput();
}

static void start(int index)
{
    Emu_Serial_Port* port = &serial_ports[index];
    port->device = emu_serial_get_device(index);

    for (int i = 0; i < SERIAL_PORTS; i++)
    {
        if ((i != index) && IsValidPointer(serial_ports[i].queue) &&
            SerialDevice::IsSameDevice(port->device.c_str(), serial_ports[i].device.c_str()))
        {
            fail(index, SERIAL_DEVICE_BUSY, false);
            return;
        }
    }

    port->queue = SerialQueue::Create(port->device.c_str());

    if (!IsValidPointer(port->queue))
        fail(index, SERIAL_DEVICE_FAILED, false);
}

static void stop(int index)
{
    Emu_Serial_Port* port = &serial_ports[index];

    if (!IsValidPointer(port->queue))
        return;

    if (port->opened)
    {
        GeardoxCore* core = emu_get_core();
        core->GetSerialPorts()->DetachCable(index);
        Log("COM%d: disconnected from %s", index + 1, port->device.c_str());
    }

    port->queue->Release();
    port->queue = NULL;
    port->opened = false;
    port->traffic = 0;
}

static void take_device(int index, const char* device)
{
    for (int i = 0; i < SERIAL_PORTS; i++)
    {
        if (i == index)
            continue;

        if (SerialDevice::IsSameDevice(device, emu_serial_get_device(i)))
        {
            stop(i);
            serial_ports[i].command_line.clear();
            serial_ports[i].automatic = false;
            serial_ports[i].wanted = false;
            serial_ports[i].error = SERIAL_DEVICE_OK;
        }

        if (SerialDevice::IsSameDevice(device, config_serial.device[i].c_str()))
            config_serial.device[i].clear();
    }
}

static void fail(int index, Serial_Device_Error error, bool lost)
{
    Emu_Serial_Port* port = &serial_ports[index];
    char message[256];
    char tag[16];
    std::string name = get_short_name(port->device.c_str());
    stop(index);
    port->wanted = false;
    port->error = error;
    snprintf(message, sizeof(message), lost ? "COM%d lost %s" : "COM%d can't open %s", index + 1, name.c_str());
    snprintf(tag, sizeof(tag), "serial%d", index);
    Log("%s: %s", message, get_error_text(error));
    gui_notify(gui_NotificationWarning, ICON_MD_CABLE, message, get_error_text(error), tag);
}

static void check_automatic(int index)
{
    Emu_Serial_Port* port = &serial_ports[index];
    port->automatic = false;

    if (emu_mcp_is_running())
        return;

    std::vector<SerialDeviceInfo> devices;
    SerialDevice::ListDevices(devices);

    for (size_t i = 0; i < devices.size(); i++)
    {
        if (devices[i].path == config_serial.device[index])
        {
            port->wanted = true;
            return;
        }
    }

    char message[256];
    char tag[16];
    snprintf(message, sizeof(message), "COM%d isn't connected to %s", index + 1,
        get_short_name(config_serial.device[index].c_str()).c_str());
    snprintf(tag, sizeof(tag), "serial%d", index);
    gui_notify(gui_NotificationInfo, ICON_MD_CABLE, message,
        "Choose Connect in Machine > Serial Ports when it's ready.", tag);
}

static void check_status(int index, const Serial_Queue_Status& status)
{
    Emu_Serial_Port* port = &serial_ports[index];
    char message[256];
    char tag[16];
    snprintf(tag, sizeof(tag), "serial%d", index);

    if (!port->opened)
    {
        GeardoxCore* core = emu_get_core();
        port->opened = true;
        port->format_notified = false;
        port->dropped_notified = false;
        core->GetSerialPorts()->AttachCable(index, core->GetScheduler()->GetClocks());
        snprintf(message, sizeof(message), "COM%d connected to %s", index + 1,
            get_short_name(port->device.c_str()).c_str());
        Log("%s", message);
        gui_notify(gui_NotificationSuccess, ICON_MD_CABLE, message, NULL, tag);
    }

    if (status.format_notice && status.format_refused && !port->format_notified)
    {
        char format[32];
        format_to_text(status.wanted, format, sizeof(format));
        port->format_notified = true;
        snprintf(message, sizeof(message), "%s can't use %s", get_short_name(port->device.c_str()).c_str(), format);
        gui_notify(gui_NotificationWarning, ICON_MD_CABLE, message, "The program will send and receive wrong data.", tag);
    }

    u64 output_dropped = status.output_dropped + emu_get_core()->GetSerialPorts()->GetCable(index)->GetDropped();

    if (((output_dropped + status.input_dropped) > 0) && !port->dropped_notified)
    {
        port->dropped_notified = true;
        snprintf(message, sizeof(message), "COM%d lost data", index + 1);
        gui_notify(gui_NotificationWarning, ICON_MD_CABLE, message, output_dropped > 0 ?
            "The device isn't taking it fast enough." : "The program isn't reading it fast enough.", tag);
    }
}

static const char* get_error_text(Serial_Device_Error error)
{
    switch (error)
    {
        case SERIAL_DEVICE_MISSING:
            return "The device isn't there";
        case SERIAL_DEVICE_BUSY:
            return "The device is in use";
        case SERIAL_DEVICE_DENIED:
#if defined(__linux__)
            return "No permission to use the device. Add your user to its group, usually dialout";
#else
            return "No permission to use the device";
#endif
        case SERIAL_DEVICE_NOT_SERIAL:
            return "It isn't a serial device";
        case SERIAL_DEVICE_LOST:
            return "The device was disconnected";
        default:
            return "The device can't be opened";
    }
}

static std::string get_short_name(const char* device)
{
    static const char* const k_prefixes[] = { "/dev/cu.", "/dev/serial/by-id/", "/dev/", "\\\\.\\" };

    for (size_t i = 0; i < sizeof(k_prefixes) / sizeof(k_prefixes[0]); i++)
    {
        size_t length = strlen(k_prefixes[i]);

        if (strncmp(device, k_prefixes[i], length) == 0)
            return device + length;
    }

    return device;
}

static void format_to_text(const SerialDevice::Format& format, char* text, int size)
{
    static const char k_parities[5] = { 'N', 'O', 'E', 'M', 'S' };
    snprintf(text, size, "%u %d%c%s", format.baud, format.data_bits, k_parities[MIN((int)format.parity, 4)],
        format.stop_half_bits == 2 ? "1" : (format.stop_half_bits == 3 ? "1.5" : "2"));
}
