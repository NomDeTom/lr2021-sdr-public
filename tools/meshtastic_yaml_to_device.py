#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Turn a meshtasticd Lora: YAML block into an lr2021-sdr device string.

The device string is what the C library already accepts (spidev=, gpiochip=,
reset=, busy=, ...). Reads one YAML file, prints one line on stdout. Notes go
to stderr; a refusal exits 2.
"""
import re
import sys

try:
    import yaml
except ImportError:
    sys.stderr.write('meshtastic_yaml_to_device: PyYAML is required\n')
    raise SystemExit(2)

KNOWN_KEYS = {
    'Module', 'spidev', 'spiSpeed', 'gpiochip', 'Busy', 'Reset', 'CS',
    'DIO3_TCXO_VOLTAGE', 'rfswitch_table',
}
TCXO_MILLIVOLTS = (1600, 1700, 1800, 2200, 2400, 2700, 3000, 3300)
RFSW_ROWS = {
    'MODE_STBY': 1,
    'MODE_RX': 2,
    'MODE_TX': 4,
    'MODE_RX_HF': 8,
    'MODE_TX_HF': 16,
}
RFSW_UNSUPPORTED = {'MODE_TX_HP', 'MODE_GNSS', 'MODE_WIFI'}


class Refusal(Exception):
    pass


def _chip_name(value):
    if isinstance(value, bool):
        raise Refusal('bad gpiochip value')
    if isinstance(value, int):
        return 'gpiochip%d' % value
    text = str(value)
    if text.startswith('/dev/'):
        return text
    if text.startswith('gpiochip'):
        return text
    raise Refusal('bad gpiochip value %r' % value)


def _int(value, what):
    if isinstance(value, bool) or not isinstance(value, int):
        raise Refusal('%s must be an integer' % what)
    if value < 0 or value > 1023:
        raise Refusal('%s %d is out of range' % (what, value))
    return value


def _uint(value, what):
    if isinstance(value, bool) or not isinstance(value, int) or value < 0:
        raise Refusal('%s must be a non-negative integer' % what)
    return value


def _pin(node, default_chip, what):
    if node is None:
        raise Refusal('Lora.%s is missing' % what)
    if isinstance(node, dict):
        pin = node.get('pin')
        line = node.get('line', pin)
        chip = _chip_name(node.get('gpiochip', default_chip))
        if line is None:
            raise Refusal('Lora.%s has neither pin nor line' % what)
    else:
        line = node
        chip = _chip_name(default_chip)
    return _int(line, 'Lora.%s line' % what), chip


def _tcxo(value):
    if value is None or value is False:
        return 'off'
    if value is True:
        mv = 1800
    else:
        try:
            mv = round(float(value) * 1000)
        except (TypeError, ValueError):
            raise Refusal('Lora.DIO3_TCXO_VOLTAGE %r is not a voltage' % (value,))
        if mv == 0:
            return 'off'
    if mv not in TCXO_MILLIVOLTS:
        raise Refusal('Lora.DIO3_TCXO_VOLTAGE %r is not one of the supported voltages'
                      % (value,))
    return '%.1f' % (mv / 1000.0)


def _rfswitch(table):
    pins = table.get('pins')
    if not isinstance(pins, list) or not pins:
        return None
    numbers = []
    for pin in pins:
        match = re.fullmatch(r'DIO(\d+)', str(pin))
        number = int(match.group(1)) if match else -1
        if number < 5 or number > 11:
            return None
        numbers.append(number)
    for name in RFSW_UNSUPPORTED:
        row = table.get(name)
        if isinstance(row, list) and any(str(level).upper() == 'HIGH' for level in row):
            return None
    modes = [0] * len(pins)
    for name, bit in RFSW_ROWS.items():
        row = table.get(name)
        if row is None:
            continue
        if not isinstance(row, list) or len(row) != len(pins):
            return None
        for i, level in enumerate(row):
            level = str(level).upper()
            if level == 'HIGH':
                modes[i] |= bit
            elif level != 'LOW':
                return None
    for name in table:
        if name == 'pins' or name in RFSW_ROWS or name in RFSW_UNSUPPORTED:
            continue
        row = table[name]
        if isinstance(row, list) and any(str(level).upper() == 'HIGH' for level in row):
            return None
    entries = ['%d:%d' % (number, mode)
               for number, mode in zip(numbers, modes) if mode]
    return ','.join(entries) if entries else None


def convert(config):
    lora = config.get('Lora')
    if not isinstance(lora, dict):
        raise Refusal('no Lora: block')
    module = lora.get('Module')
    if not isinstance(module, str) or module.lower() != 'lr2021':
        raise Refusal('Lora.Module is %r, not lr2021' % (module,))
    notes = []
    default_chip = lora.get('gpiochip', 0)
    _chip_name(default_chip)

    spidev = str(lora.get('spidev', 'spidev0.0'))
    if not spidev.startswith('/dev/'):
        spidev = '/dev/' + spidev
    match = re.search(r'spidev\d+\.(\d+)$', spidev)

    if 'CS' in lora:
        cs_line, _ = _pin(lora['CS'], default_chip, 'CS')
        cs_index = int(match.group(1)) if match else None
        if cs_index is None or cs_line != cs_index:
            raise Refusal('Lora.CS is a GPIO line; the backend drives only the '
                          "spidev's chip select, so remove CS or set it to %s"
                          % (cs_index if cs_index is not None else 'the spidev chip select'))

    reset_line, reset_chip = _pin(lora.get('Reset'), default_chip, 'Reset')
    busy_line, busy_chip = _pin(lora.get('Busy'), default_chip, 'Busy')

    parts = ['spidev=%s' % spidev]
    if reset_chip == busy_chip:
        parts += ['gpiochip=%s' % reset_chip]
    else:
        parts += ['gpiochip=%s' % _chip_name(default_chip)]
    parts += ['reset=%d' % reset_line, 'busy=%d' % busy_line]
    if reset_chip != busy_chip:
        parts += ['reset_chip=%s' % reset_chip, 'busy_chip=%s' % busy_chip]
    if 'spiSpeed' in lora:
        parts.append('spi_hz=%d' % _uint(lora['spiSpeed'], 'Lora.spiSpeed'))
    parts.append('tcxo=%s' % _tcxo(lora.get('DIO3_TCXO_VOLTAGE')))
    if 'rfswitch_table' in lora:
        if isinstance(lora['rfswitch_table'], dict):
            rfsw = _rfswitch(lora['rfswitch_table'])
            if rfsw:
                parts.append('rfsw=%s' % rfsw)
            else:
                notes.append('rfswitch_table does not map to the backend format; leaving rfsw unset')
        else:
            notes.append('rfswitch_table is not a map; leaving rfsw unset')

    for key in lora:
        if key not in KNOWN_KEYS:
            notes.append('ignoring Lora.%s' % key)
    return ','.join(parts), notes


def main(argv):
    if len(argv) != 1:
        sys.stderr.write('usage: meshtastic_yaml_to_device.py YAML\n')
        return 2
    try:
        with open(argv[0]) as handle:
            config = yaml.safe_load(handle)
        if not isinstance(config, dict):
            raise Refusal('the YAML file has no top-level map')
        device, notes = convert(config)
    except Refusal as error:
        sys.stderr.write('meshtastic_yaml_to_device: %s\n' % error)
        return 2
    except OSError as error:
        sys.stderr.write('meshtastic_yaml_to_device: %s\n' % error)
        return 2
    for note in notes:
        sys.stderr.write('meshtastic_yaml_to_device: %s\n' % note)
    print(device)
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
