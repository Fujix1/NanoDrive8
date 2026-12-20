local exports = {
    name = 'x68k_midirec',
    version = '1.0.0',
    description = 'X68000 MIDI recorder',
    license = 'BSD-3-Clause',
    author = { name = 'NanoDrive' }
}

local subscriptions = {}
local register_base = 0xeafa00
local pulses_per_quarter = 1000
local ticks_per_second = pulses_per_quarter * 2
local max_delta = 0x0fffffff

local function vlq(value)
    local bytes = string.char(value & 0x7f)
    value = value >> 7
    while value > 0 do
        bytes = string.char(0x80 | (value & 0x7f)) .. bytes
        value = value >> 7
    end
    return bytes
end

local function new_parser(emit)
    local running, status, needed, data, sysex
    local function reset()
        running, status, needed, data, sysex = nil, nil, 0, {}, nil
    end

    local function byte(value)
        if value >= 0xf8 then
            -- Real-time messages can appear between any two MIDI bytes.
            emit('\xf7\x01' .. string.char(value), string.char(value))
            return
        end

        if sysex then
            if value < 0x80 then
                sysex[#sysex + 1] = string.char(value)
                return
            elseif value == 0xf7 then
                sysex[#sysex + 1] = '\xf7'
                local payload = table.concat(sysex)
                sysex = nil
                emit('\xf0' .. vlq(#payload) .. payload, '\xf0' .. payload)
                return
            end
            sysex = nil -- A new status aborts an unterminated SysEx.
        end

        if value >= 0x80 then
            status, data = value, {}
            if value < 0xf0 then
                running = value
                local kind = value >> 4
                needed = (kind == 0xc or kind == 0xd) and 1 or 2
            else
                running = nil
                if value == 0xf0 then
                    sysex, status = {}, nil
                elseif value == 0xf1 or value == 0xf3 then
                    needed = 1
                elseif value == 0xf2 then
                    needed = 2
                else
                    status = nil
                    if value == 0xf6 or value == 0xf7 then
                        emit('\xf7\x01' .. string.char(value), string.char(value))
                    end
                end
            end
            return
        end

        if not status then return end
        data[#data + 1] = value
        if #data == needed then
            local message = string.char(status, table.unpack(data))
            if status < 0xf0 then
                emit(message, message)
            else
                emit('\xf7' .. vlq(#message) .. message, message)
            end
            status, data = running, {}
        end
    end

    reset()
    return byte, reset
end

function exports.startplugin()
    local tap, file, path, first_time
    local last_tick, track_size, event_count, session = 0, 0, 0, 0
    local failed = false
    local trace = os.getenv('X68K_MIDIREC_TRACE') == '1'
    local folder = os.getenv('X68K_MIDIREC_DIR')
    if not folder or folder == '' then folder = '.' end

    local function check(result, err)
        if result then return result end
        failed = true
        emu.print_error('x68k_midirec: ' .. tostring(err) .. '\n')
        if file then
            file:close()
            file = nil
        end
        return nil
    end

    local function write_track(bytes)
        if not check(file:write(bytes)) then return false end
        track_size = track_size + #bytes
        return true
    end

    local function open_recording(now)
        session = session + 1
        path = string.format('%s/%s-midi-%s-%d-%d.mid',
            folder, emu.romname(), os.date('%Y%m%d-%H%M%S'), emu.pid(), session)
        file = check(io.open(path, 'wb'))
        if not file then return end
        first_time = now
        -- SMF format 0, 120 BPM, 0.5 ms per tick.
        local header = string.pack('>c4I4I2I2I2c4I4',
            'MThd', 6, 0, 1, pulses_per_quarter, 'MTrk', 0)
        if check(file:write(header)) and write_track('\x00\xff\x51\x03\x07\xa1\x20') then
            print('x68k_midirec: recording ' .. path)
        end
    end

    local function emit(event, message)
        if failed then return end
        local now = manager.machine.time:as_double()
        if not file then open_recording(now) end
        if not file then return end

        local tick = math.max(last_tick, math.floor((now - first_time) * ticks_per_second + 0.5))
        local delta = tick - last_tick
        while delta > max_delta do
            -- Empty text event extends a gap beyond the SMF delta field.
            if not write_track(vlq(max_delta) .. '\xff\x01\x00') then return end
            delta = delta - max_delta
        end
        if not write_track(vlq(delta) .. event) then return end
        last_tick, event_count = tick, event_count + 1

        if trace then
            local hex = {}
            for i = 1, #message do hex[i] = string.format('%02X', message:byte(i)) end
            print(string.format('x68k_midirec: %10.4f  %s',
                tick / ticks_per_second, table.concat(hex, ' ')))
        end
    end

    local parse_byte, reset_parser = new_parser(emit)

    local function finish()
        if not file then return end
        if not write_track('\x00\xff\x2f\x00')
            or not check(file:seek('set', 18))
            or not check(file:write(string.pack('>I4', track_size))) then
            return
        end
        local closed, err = file:close()
        file = nil
        if check(closed, err) then
            print(string.format('x68k_midirec: saved %s (%d events)', path, event_count))
        end
    end

    local function stop()
        if tap then
            tap:remove()
            tap = nil
        end
        finish()
        failed, last_tick, track_size, event_count = false, 0, 0, 0
        reset_parser()
    end

    subscriptions.reset = emu.add_machine_reset_notifier(function()
        stop()
        local devices = manager.machine.devices
        if not devices[':exp1:x68k_midi'] then
            emu.print_warning('x68k_midirec: start X68000 with -exp1 x68k_midi\n')
            return
        end
        local space = devices[':maincpu'].spaces['program']
        local width = space.data_width
        local bank = 0

        tap = space:install_write_tap(register_base, register_base + 0x0f, exports.name,
            function(offset, data, mask)
                -- The board decodes the odd byte lanes of the big-endian bus.
                for address = offset + 1, offset + width // 8 - 1, 2 do
                    local shift = width - 8 * (address - offset + 1)
                    if ((mask >> shift) & 0xff) ~= 0 then
                        local value = (data >> shift) & 0xff
                        if address == register_base + 3 then
                            bank = (value & 0x80) ~= 0 and 0 or (value & 0x0f)
                        elseif address == register_base + 0x0d and bank == 5 then
                            parse_byte(value)
                        end
                    end
                end
            end)
        print('x68k_midirec: waiting for MIDI from YM3802')
    end)
    subscriptions.stop = emu.add_machine_stop_notifier(stop)
end

return exports
