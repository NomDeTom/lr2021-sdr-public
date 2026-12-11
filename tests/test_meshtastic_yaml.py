# SPDX-License-Identifier: MIT
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TOOL = ROOT / 'tools' / 'meshtastic_yaml_to_device.py'
FIXTURES = Path(__file__).resolve().parent / 'fixtures'

try:
    import yaml  # noqa: F401
except ImportError:
    print('PyYAML not installed: skipped')
    sys.exit(77)

LYRA = """\
Lora:
  Module: lr2021
  Busy:
    pin: 17
    gpiochip: 0
    line: 17
  Reset:
    pin: 14
    gpiochip: 0
    line: 14
  spidev: spidev0.0
  spiSpeed: 16000000
"""

LYRA_STRING = ('spidev=/dev/spidev0.0,gpiochip=gpiochip0,reset=14,busy=17,'
               'spi_hz=16000000,tcxo=off')


def run(text, *args):
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / 'config.yaml'
        path.write_text(text)
        return subprocess.run([sys.executable, str(TOOL), str(path), *args],
                              capture_output=True, text=True)


class YamlConverterTests(unittest.TestCase):
    def test_lyra_map_gives_the_backend_defaults(self):
        r = run(LYRA)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout.strip(), LYRA_STRING)

    def test_bare_pin_numbers_and_the_default_chip(self):
        r = run("""\
Lora:
  Module: LR2021
  gpiochip: 1
  Busy: 17
  Reset: 14
  spidev: spidev0.0
  spiSpeed: 2000000
""")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout.strip(),
                         'spidev=/dev/spidev0.0,gpiochip=gpiochip1,reset=14,busy=17,'
                         'spi_hz=2000000,tcxo=off')

    def test_per_pin_gpiochip_overrides_the_top_level(self):
        r = run("""\
Lora:
  Module: lr2021
  gpiochip: 0
  Busy:
    line: 17
    gpiochip: 1
  Reset:
    line: 14
    gpiochip: 1
  spidev: spidev0.0
""")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn('gpiochip=gpiochip1', r.stdout)
        self.assertNotIn('reset_chip=', r.stdout)

    def test_split_chips_emit_per_line_chip_keys(self):
        r = run((FIXTURES / 'lora-lyra-zero-RAK6421-13300-slot1-lr2021.yaml').read_text())
        self.assertEqual(r.returncode, 0, r.stderr)
        out = r.stdout.strip()
        self.assertIn('gpiochip=gpiochip0', out)
        self.assertIn('reset=25', out)
        self.assertIn('busy=12', out)
        self.assertIn('reset_chip=gpiochip1', out)
        self.assertIn('busy_chip=gpiochip0', out)
        self.assertIn('tcxo=1.8', out)

    def test_a_non_lr2021_module_is_refused_by_name(self):
        r = run(LYRA.replace('Module: lr2021', 'Module: sx1262'))
        self.assertEqual(r.returncode, 2)
        self.assertIn('sx1262', r.stderr)
        self.assertEqual(r.stdout, '')

    def test_a_gpio_chip_select_is_refused(self):
        r = run(LYRA + '  CS:\n    pin: 18\n    gpiochip: 0\n    line: 18\n')
        self.assertEqual(r.returncode, 2)
        self.assertIn('chip select', r.stderr)
        self.assertEqual(r.stdout, '')

    def test_ignored_keys_are_noted(self):
        r = run(LYRA + """\
  IRQ: 25
  RXen: 26
  TXen: 18
  Enable_Pins:
    - pin: 58
      gpiochip: 1
      line: 26
  SX126X_MAX_POWER: 22
""")
        self.assertEqual(r.returncode, 0, r.stderr)
        for key in ('IRQ', 'RXen', 'TXen', 'Enable_Pins', 'SX126X_MAX_POWER'):
            self.assertIn(key, r.stderr)

    def test_tcxo_true_uses_the_meshtasticd_default(self):
        r = run(LYRA.replace('Module: lr2021', 'Module: lr2021\n  DIO3_TCXO_VOLTAGE: true'))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn('tcxo=1.8', r.stdout)

    def test_an_unknown_tcxo_voltage_is_refused(self):
        r = run(LYRA.replace('Module: lr2021', 'Module: lr2021\n  DIO3_TCXO_VOLTAGE: 1.75'))
        self.assertEqual(r.returncode, 2)
        self.assertIn('TCXO', r.stderr)

    def test_the_rfswitch_table_is_translated(self):
        r = run(LYRA + """\
  rfswitch_table:
    pins: [DIO5, DIO6]
    MODE_STBY: [LOW, LOW]
    MODE_RX: [HIGH, LOW]
    MODE_TX: [HIGH, HIGH]
    MODE_TX_HF: [LOW, HIGH]
    MODE_RX_HF: [LOW, LOW]
""")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn('rfsw=5:6,6:20', r.stdout)

    def test_an_untranslatable_rfswitch_table_is_ignored_with_a_note(self):
        r = run(LYRA + """\
  rfswitch_table:
    pins: [DIO5, DIO6]
    MODE_TX_HP: [HIGH, LOW]
""")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertNotIn('rfsw=', r.stdout)
        self.assertIn('rfswitch', r.stderr)


if __name__ == '__main__':
    unittest.main()
