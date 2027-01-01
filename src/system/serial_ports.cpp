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

#include "serial_ports.h"
#include "uart.h"
#include "pic.h"
#include "scheduler.h"
#include "../input/serial_mouse.h"
#include "../network/serial_link.h"
#include "../network/network_port.h"
#include "../common/trace_logger.h"
#include "../common/state_serializer.h"

SerialPorts::SerialPorts()
{
    InitPointer(m_pic);
    InitPointer(m_scheduler);
    InitPointer(m_port);
    m_trace_logger = TraceLogger::GetDisabled();
    m_mouse_attached = false;

    for (int i = 0; i < SERIAL_PORTS; i++)
    {
        m_uart[i] = new UART();
        m_links[i] = new SerialLink();
        m_cables[i] = new SerialCable();
        m_irq[i] = false;
        m_modem_outputs[i] = 0;
    }

    m_mouse = new SerialMouse();
}

SerialPorts::~SerialPorts()
{
    for (int i = 0; i < SERIAL_PORTS; i++)
    {
        SafeDelete(m_uart[i]);
        SafeDelete(m_links[i]);
        SafeDelete(m_cables[i]);
    }

    SafeDelete(m_mouse);
}

void SerialPorts::Init(PIC* pic, Scheduler* scheduler, Input* input, NetworkPort* port)
{
    m_pic = pic;
    m_scheduler = scheduler;
    m_port = port;
    m_mouse->Init(input);

    for (int i = 0; i < SERIAL_PORTS; i++)
        m_links[i]->Init(m_uart[i], port, i);
}

void SerialPorts::SetLinks(int com1, int com2)
{
    m_links[0]->SetKind(m_mouse_attached ? SERIAL_LINK_NONE : com1);
    m_links[1]->SetKind(com2);
}

void SerialPorts::PollLinks(u64 clocks)
{
    int channel = 0;
    int kind = 0;
    int peer = 0;
    int size = 0;
    u8 data[NETWORK_SERIAL_RECORD];
    bool any = false;

    while (m_port->TakeReceivedSerial(&channel, &kind, &peer, data, &size))
    {
        if ((channel >= 0) && (channel < SERIAL_PORTS))
            m_links[channel]->Receive(kind, peer, data, size, clocks);

        any = true;
    }

    if (any)
    {
        UpdateIRQ();
        UpdateEvent();
    }
}

SerialLink* SerialPorts::GetLink(int index)
{
    return m_links[index];
}

int SerialPorts::GetLinkKind(int index) const
{
    return m_links[index]->GetKind();
}

bool SerialPorts::IsPortFree(int index) const
{
    return (m_links[index]->GetKind() == SERIAL_LINK_NONE) && !((index == 0) && m_mouse_attached);
}

void SerialPorts::AttachCable(int index, u64 clocks)
{
    m_cables[index]->Attach();
    StartCableCharacter(index, clocks);
    FlushCable(index, clocks);
}

void SerialPorts::DetachCable(int index)
{
    m_cables[index]->Detach();

    if (IsPortFree(index))
        m_uart[index]->SetModemInputs(0);

    UpdateIRQ();
    UpdateEvent();
}

void SerialPorts::SetCableInputs(int index, u8 inputs)
{
    SerialCable* cable = m_cables[index];

    if (!cable->IsAttached() || (inputs == cable->GetInputs()))
        return;

    cable->SetInputs(inputs);
    m_uart[index]->SetModemInputs(inputs);
    UpdateIRQ();
}

void SerialPorts::ReceiveCable(int index, const u8* data, u32 size, u32 waiting, u64 clocks)
{
    SerialCable* cable = m_cables[index];

    if (!cable->IsAttached())
        return;

    cable->Receive(data, size, clocks);
    cable->SetBacklog(waiting, m_uart[index]->GetCharacterClocks(), GDOX_MACHINE_CLOCK_RATE);
    UpdateEvent();
}

void SerialPorts::FlushCables(u64 clocks)
{
    for (int i = 0; i < SERIAL_PORTS; i++)
    {
        if (m_cables[i]->IsAttached())
            FlushCable(i, clocks);
    }
}

void SerialPorts::BeginSpeculation()
{
    for (int i = 0; i < SERIAL_PORTS; i++)
    {
        if (m_cables[i]->IsAttached())
            m_cables[i]->BeginSpeculation();
    }
}

void SerialPorts::EndSpeculation(u64 clocks)
{
    for (int i = 0; i < SERIAL_PORTS; i++)
    {
        if (!m_cables[i]->IsSpeculative())
            continue;

        m_cables[i]->EndSpeculation();
        FlushCableFormat(i, clocks);
        FlushCable(i, clocks);
    }
}

SerialCable* SerialPorts::GetCable(int index)
{
    return m_cables[index];
}

void SerialPorts::SetTraceLogger(TraceLogger* trace_logger)
{
    m_trace_logger = TraceLogger::Resolve(trace_logger);
    m_mouse->SetTraceLogger(trace_logger);
}

void SerialPorts::SetMouse(bool attached)
{
    m_mouse_attached = attached;
}

void SerialPorts::Reset()
{
    for (int i = 0; i < SERIAL_PORTS; i++)
    {
        m_uart[i]->Reset();
        m_links[i]->Reset();
        m_modem_outputs[i] = 0;

        if (!m_cables[i]->IsAttached())
            continue;

        if (IsPortFree(i))
        {
            m_cables[i]->Reset();
            m_uart[i]->SetModemInputs(m_cables[i]->GetInputs());
        }
        else
            m_cables[i]->Detach();
    }

    m_mouse->Reset();
    UpdateIRQ();
    UpdateEvent();
}

bool SerialPorts::Decodes(u16 port) const
{
    return GetIndex(port) >= 0;
}

u8 SerialPorts::Read(u16 port, u64 clocks)
{
    int index = GetIndex(port);

    Synchronize(clocks);
    u8 value = m_uart[index]->Read(port & 0x07, clocks);

    if (unlikely(m_trace_logger->IsEventEnabled(TRACE_SERIAL, TRACE_SERIAL_READ)) && (port & 0x07) == 0 &&
        (m_uart[index]->GetState()->lcr & 0x80) == 0)
        TraceEvent(TRACE_SERIAL_READ, index, 0, value, 0);

    UpdateIRQ();
    UpdateEvent();
    return value;
}

u8 SerialPorts::Peek(u16 port) const
{
    return m_uart[GetIndex(port)]->Peek(port & 0x07);
}

void SerialPorts::Write(u16 port, u8 value, u64 clocks)
{
    int index = GetIndex(port);
    u8 reg = port & 0x07;

    Synchronize(clocks);

    bool cable = m_cables[index]->IsAttached();
    bool idle = !m_uart[index]->GetState()->tsr_full;

    if (cable)
        BeginCableWrite(index, reg);

    if (unlikely(m_trace_logger->IsEnabled(TRACE_SERIAL)))
        WriteTraced(index, reg, value, clocks);
    else
        m_uart[index]->Write(reg, value, clocks);

    if (reg == 4)
        UpdateModemLines(index, clocks);

    if (cable)
        EndCableWrite(index, reg, idle, clocks);

    UpdateIRQ();
    UpdateEvent();
}

void SerialPorts::WriteTraced(int index, u8 reg, u8 value, u64 clocks)
{
    UART::UART_State* state = m_uart[index]->GetState();
    bool dlab = (state->lcr & 0x80) != 0;
    u32 config = (u32)state->lcr | ((u32)state->fcr << 8) | ((u32)state->ier << 16) | ((u32)state->mcr << 24);
    u32 divisor = m_uart[index]->GetDivisor();

    m_uart[index]->Write(reg, value, clocks);

    if (m_trace_logger->IsEventEnabled(TRACE_SERIAL, TRACE_SERIAL_WRITE))
        TraceEvent(TRACE_SERIAL_WRITE, index, reg, value, dlab ? 1 : 0);

    u32 now = (u32)state->lcr | ((u32)state->fcr << 8) | ((u32)state->ier << 16) | ((u32)state->mcr << 24);

    if (m_trace_logger->IsEventEnabled(TRACE_SERIAL, TRACE_SERIAL_CONFIG) &&
        (now != config || m_uart[index]->GetDivisor() != divisor))
        TraceEvent(TRACE_SERIAL_CONFIG, index, reg, value, 0);
}

u64 SerialPorts::GetReadStableUntil(u16 port) const
{
    return m_uart[GetIndex(port)]->GetReadStableUntil(port & 0x07);
}

void SerialPorts::HandleEvent(u64 clocks)
{
    Synchronize(clocks);
}

// Every event due by the clock settles in order, the mouse's bytes reaching COM1 as they end
void SerialPorts::Synchronize(u64 clocks)
{
    u64 next = GetNextClocks();

    if (next > clocks)
        return;

    while (next <= clocks)
    {
        u8 value = 0;

        if (next == m_uart[0]->GetNextEventClocks())
            HandleUART(0, next);
        else if (next == m_uart[1]->GetNextEventClocks())
            HandleUART(1, next);
        else if (next == m_links[0]->GetNextEventClocks())
            m_links[0]->HandleEvent(next);
        else if (next == m_links[1]->GetNextEventClocks())
            m_links[1]->HandleEvent(next);
        else if (next == m_cables[0]->GetNextEventClocks())
            HandleCable(0, next);
        else if (next == m_cables[1]->GetNextEventClocks())
            HandleCable(1, next);
        else if (m_mouse->HandleEvent(next, value))
        {
            m_uart[0]->Receive(value, k_serial_mouse_data_bits, k_serial_mouse_divisor, next);

            if (unlikely(m_trace_logger->IsEventEnabled(TRACE_SERIAL, TRACE_SERIAL_RECEIVE)))
                TraceEvent(TRACE_SERIAL_RECEIVE, 0, 0, value, 0);
        }

        UpdateIRQ();
        next = GetNextClocks();
    }

    UpdateEvent();
}

u64 SerialPorts::GetNextClocks() const
{
    u64 next = MIN(m_uart[0]->GetNextEventClocks(), m_uart[1]->GetNextEventClocks());
    next = MIN(next, MIN(m_links[0]->GetNextEventClocks(), m_links[1]->GetNextEventClocks()));
    next = MIN(next, MIN(m_cables[0]->GetNextEventClocks(), m_cables[1]->GetNextEventClocks()));
    return m_mouse_attached ? MIN(next, m_mouse->GetNextEventClocks()) : next;
}

void SerialPorts::HandleUART(int index, u64 clocks)
{
    const UART::UART_State* state = m_uart[index]->GetState();
    bool ended = state->tsr_full && (state->tx_clocks <= clocks);
    u8 value = 0;
    bool sent = m_uart[index]->HandleEvent(clocks, value);

    if (ended && m_cables[index]->IsAttached())
    {
        m_cables[index]->EndCharacter(value, sent, clocks);

        if (state->tsr_full)
            StartCableCharacter(index, clocks);
    }

    if (sent)
        Transmitted(index, value, clocks);
}

void SerialPorts::HandleCable(int index, u64 clocks)
{
    bool transmitting = m_uart[index]->GetState()->tsr_full;
    u8 value = m_cables[index]->TakeReceived(m_uart[index]->GetCharacterClocks(), transmitting);
    m_uart[index]->ReceiveLinked(value, clocks);

    if (unlikely(m_trace_logger->IsEventEnabled(TRACE_SERIAL, TRACE_SERIAL_RECEIVE)))
        TraceEvent(TRACE_SERIAL_RECEIVE, index, 0, value, 0);
}

SerialCable::SerialCable_Format SerialPorts::GetCableFormat(int index) const
{
    u8 lcr = m_uart[index]->GetState()->lcr;
    SerialCable::SerialCable_Format format;
    format.baud = MAX(k_uart_clock / (16 * m_uart[index]->GetDivisor()), (u32)1);
    format.data_bits = 5 + (lcr & 0x03);
    format.stop_half_bits = (lcr & 0x04) == 0 ? 2 : (format.data_bits == 5 ? 3 : 4);

    if ((lcr & 0x08) == 0)
        format.parity = SERIAL_CABLE_PARITY_NONE;
    else if ((lcr & 0x20) != 0)
        format.parity = (lcr & 0x10) != 0 ? SERIAL_CABLE_PARITY_SPACE : SERIAL_CABLE_PARITY_MARK;
    else
        format.parity = (lcr & 0x10) != 0 ? SERIAL_CABLE_PARITY_EVEN : SERIAL_CABLE_PARITY_ODD;

    return format;
}

void SerialPorts::BeginCableWrite(int index, u8 reg)
{
    const UART::UART_State* state = m_uart[index]->GetState();

    if ((reg == 0) && ((state->lcr & 0x80) == 0) && ((state->fcr & 0x01) == 0))
        m_cables[index]->LimitRestored(state->tsr_full ? 1 : 0);
}

void SerialPorts::EndCableWrite(int index, u8 reg, bool idle, u64 clocks)
{
    const UART::UART_State* state = m_uart[index]->GetState();

    if (idle && state->tsr_full)
        StartCableCharacter(index, clocks);

    if (reg == 2)
        m_cables[index]->LimitRestored(state->tx_count + (state->tsr_full ? 1 : 0));

    if (((reg == 3) && ((state->lcr & 0x40) != 0)) || (reg == 4))
        FlushCable(index, clocks);
    else if (reg == 3)
        m_cables[index]->SetBreak(false, clocks);
}

void SerialPorts::StartCableCharacter(int index, u64 clocks)
{
    m_cables[index]->StartCharacter(GetCableFormat(index));
    FlushCableFormat(index, clocks);
}

void SerialPorts::FlushCableFormat(int index, u64 clocks)
{
    if ((m_uart[index]->GetState()->lcr & 0x80) == 0)
        m_cables[index]->SetFormat(GetCableFormat(index), clocks);
}

void SerialPorts::FlushCable(int index, u64 clocks)
{
    const UART::UART_State* state = m_uart[index]->GetState();

    if (!state->tsr_full)
        FlushCableFormat(index, clocks);

    m_cables[index]->SetLines(m_uart[index]->GetModemOutputs(), clocks);
    m_cables[index]->SetBreak(((state->lcr & 0x40) != 0) && !m_uart[index]->IsLoopback(), clocks);
}

void SerialPorts::Transmitted(int index, u8 value, u64 clocks)
{
    if (unlikely(m_trace_logger->IsEventEnabled(TRACE_SERIAL, TRACE_SERIAL_TRANSMIT)))
        TraceEvent(TRACE_SERIAL_TRANSMIT, index, 0, value, 0);

    if (m_links[index]->GetKind() != SERIAL_LINK_NONE)
        m_links[index]->Transmit(value, clocks);
}

int SerialPorts::GetIndex(u16 port) const
{
    for (int i = 0; i < SERIAL_PORTS; i++)
    {
        if ((port & 0xFFF8) == k_serial_ports_base[i])
            return i;
    }

    return -1;
}

void SerialPorts::UpdateModemLines(int index, u64 clocks)
{
    u8 outputs = m_uart[index]->GetModemOutputs();

    if (outputs == m_modem_outputs[index])
        return;

    m_modem_outputs[index] = outputs;

    if (unlikely(m_trace_logger->IsEventEnabled(TRACE_SERIAL, TRACE_SERIAL_MODEM)))
        TraceEvent(TRACE_SERIAL_MODEM, index, 4, outputs, 0);

    if (index == 0 && m_mouse_attached)
        m_mouse->SetRTS((outputs & k_uart_rts) != 0, clocks);

    if (m_links[index]->GetKind() != SERIAL_LINK_NONE)
        m_links[index]->SetOutputs(outputs, clocks);

    if (m_cables[index]->IsAttached())
        FlushCable(index, clocks);
}

void SerialPorts::UpdateIRQ()
{
    for (int i = 0; i < SERIAL_PORTS; i++)
    {
        bool irq = m_uart[i]->IsInterruptPending();

        if (irq == m_irq[i])
            continue;

        m_irq[i] = irq;
        m_pic->SetIRQLine(k_serial_ports_irq[i], irq);

        if (unlikely(m_trace_logger->IsEventEnabled(TRACE_SERIAL, TRACE_SERIAL_IRQ)))
            TraceEvent(TRACE_SERIAL_IRQ, i, 2, 0, irq ? 1 : 0);
    }
}

void SerialPorts::UpdateEvent()
{
    m_scheduler->Schedule(SCHEDULER_EVENT_SERIAL, GetNextClocks());
}

UART* SerialPorts::GetUART(int index)
{
    return m_uart[index];
}

SerialMouse* SerialPorts::GetMouse()
{
    return m_mouse;
}

bool SerialPorts::IsMouseAttached() const
{
    return m_mouse_attached;
}

bool SerialPorts::GetIRQ(int index) const
{
    return m_irq[index];
}

void SerialPorts::TraceEvent(u8 event, int index, u8 reg, u8 value, u8 flags)
{
    const UART* uart = m_uart[index];
    const UART::UART_State* state = m_uart[index]->GetState();
    GDOX_Trace_Entry* entry = m_trace_logger->Begin(TRACE_SERIAL, event);
    entry->flags |= event == TRACE_SERIAL_WRITE && flags != 0 ? TRACE_SERIAL_FLAG_DLAB : 0;
    entry->serial.port = (u8)index;
    entry->serial.reg = reg;
    entry->serial.value = value;
    entry->serial.flags = flags;
    entry->serial.divisor = (u16)uart->GetDivisor();
    entry->serial.lcr = state->lcr;
    entry->serial.fcr = state->fcr;
    entry->serial.ier = state->ier;
    entry->serial.mcr = state->mcr;
    entry->serial.lsr = uart->GetLineStatus();
    entry->serial.msr = state->msr;
    entry->serial.iir = uart->GetInterruptIdentification();
}

void SerialPorts::SaveState(std::ostream& stream)
{
    StateSerializer serializer(stream);
    Serialize(serializer);
}

void SerialPorts::LoadState(std::istream& stream, int version)
{
    UNUSED(version);
    StateSerializer serializer(stream);
    Serialize(serializer);

    for (int i = 0; i < SERIAL_PORTS; i++)
    {
        m_uart[i]->SanitizeState();
        m_links[i]->SanitizeState();
    }

    m_mouse->SanitizeState();

    for (int i = 0; i < SERIAL_PORTS; i++)
        m_pic->SetIRQLine(k_serial_ports_irq[i], m_irq[i]);

    LoadCables();
    UpdateIRQ();
    UpdateEvent();
}

void SerialPorts::LoadCables()
{
    for (int i = 0; i < SERIAL_PORTS; i++)
    {
        SerialCable* cable = m_cables[i];

        if (!IsPortFree(i))
        {
            cable->Detach();
            continue;
        }

        if (cable->RestoreCheckpoint())
            continue;

        m_uart[i]->SetModemInputs(cable->GetInputs());

        if (!cable->IsAttached())
            continue;

        const UART::UART_State* state = m_uart[i]->GetState();
        cable->Restart(state->tx_count + (state->tsr_full ? 1 : 0));
        StartCableCharacter(i, m_scheduler->GetClocks());
        FlushCable(i, m_scheduler->GetClocks());
    }
}

void SerialPorts::Serialize(StateSerializer& serializer)
{
    for (int i = 0; i < SERIAL_PORTS; i++)
    {
        m_uart[i]->Serialize(serializer);
        G_SERIALIZE(serializer, m_irq[i]);
        G_SERIALIZE(serializer, m_modem_outputs[i]);
        m_links[i]->Serialize(serializer);
    }

    m_mouse->Serialize(serializer);
}
