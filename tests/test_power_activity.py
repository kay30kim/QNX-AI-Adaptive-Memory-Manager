import sys
from pathlib import Path
import unittest
from unittest.mock import Mock

sys.path.insert(0,str(Path(__file__).resolve().parents[1]/'host'))
from power_activity import keep_awake, check_power, PowerConditionError


class WakeTests(unittest.TestCase):
    def test_restores_existing_thread_state(self):
        call=Mock(side_effect=[0x80000002,0x80000003])
        with keep_awake(call) as active:
            self.assertTrue(active)
        self.assertEqual(call.call_args_list[-1].args,(0x80000002,))

    def test_interrupt_and_error_release_request(self):
        for error in (KeyboardInterrupt,ValueError):
            call=Mock(side_effect=[0x80000000,0x80000001])
            with self.assertRaises(error):
                with keep_awake(call):raise error()
            self.assertEqual(call.call_args_list[-1].args,(0x80000000,))

    def test_rejected_request_does_not_run_experiment(self):
        call=Mock(return_value=0)
        with self.assertRaises(OSError):
            with keep_awake(call):self.fail('Experiment ran without its wake request')
        self.assertEqual(call.call_count,1)

    def test_low_battery_or_long_run_needs_charger(self):
        for long_run,percent in ((False,10),(True,90)):
            with self.assertRaises(PowerConditionError):
                check_power(long_run,{'ac_connected':False,'battery_percent':percent})

    def test_ac_or_short_run_with_charged_battery_is_allowed(self):
        check_power(True,{'ac_connected':True,'battery_percent':10})
        check_power(False,{'ac_connected':False,'battery_percent':90})


if __name__=='__main__':unittest.main()
