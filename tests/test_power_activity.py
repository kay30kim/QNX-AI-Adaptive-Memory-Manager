import sys
import importlib.util
from pathlib import Path
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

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

    def test_display_request_is_opt_in_and_restores_previous_flags(self):
        for display, requested in ((False,0x80000001),(True,0x80000003)):
            for previous in (0x80000000,0x80000001,0x80000002,0x80000003):
                call=Mock(side_effect=[previous,requested])
                with keep_awake(call,keep_display=display):
                    self.assertEqual(call.call_args_list[0].args,(requested,))
                self.assertEqual(call.call_args_list[-1].args,(previous,))

    def test_display_request_is_released_on_failure_or_interrupt(self):
        for error in (KeyboardInterrupt,RuntimeError):
            call=Mock(side_effect=[0x80000000,0x80000003])
            with self.assertRaises(error):
                with keep_awake(call,keep_display=True):raise error()
            self.assertEqual(call.call_args_list[0].args,(0x80000003,))
            self.assertEqual(call.call_args_list[-1].args,(0x80000000,))

    def test_rejected_request_does_not_run_experiment(self):
        for display in (False,True):
            call=Mock(return_value=0)
            with self.assertRaises(OSError):
                with keep_awake(call,keep_display=display):self.fail('Experiment ran without its wake request')
            self.assertEqual(call.call_count,1)

    def test_campaign_holds_display_and_releases_it_after_failure(self):
        path=Path(__file__).resolve().parents[1]/'host/benchmark_campaign.py'
        spec=importlib.util.spec_from_file_location('power_test_campaign',path)
        campaign=importlib.util.module_from_spec(spec);spec.loader.exec_module(campaign)
        args=SimpleNamespace(apps='multi',requests=1750,no_api=True,profiles=['pressure'],repeats=1,seconds=60,soak_seconds=600,seed=42)
        for fail in (False,True):
            call=Mock(side_effect=[0x80000000,0x80000003])
            run=Mock(return_value=0,side_effect=RuntimeError('test failure') if fail else None)
            with patch.object(campaign,'check_power',return_value={'ac_connected':True}), \
                 patch.object(campaign,'keep_awake',side_effect=lambda **kw:keep_awake(call,**kw)), \
                 patch.object(campaign,'campaign',run):
                if fail:
                    with self.assertRaises(RuntimeError):campaign.main(args)
                else:self.assertEqual(campaign.main(args),0)
            self.assertEqual(call.call_args_list[0].args,(0x80000003,))
            self.assertEqual(call.call_args_list[-1].args,(0x80000000,))
            power=run.call_args.args[2]
            self.assertTrue(power['display_hold_requested'])
            self.assertTrue(power['windows_display_request'])

    def test_low_battery_or_long_run_needs_charger(self):
        for long_run,percent in ((False,10),(True,90)):
            with self.assertRaises(PowerConditionError):
                check_power(long_run,{'ac_connected':False,'battery_percent':percent})

    def test_ac_or_short_run_with_charged_battery_is_allowed(self):
        check_power(True,{'ac_connected':True,'battery_percent':10})
        check_power(False,{'ac_connected':False,'battery_percent':90})


if __name__=='__main__':unittest.main()
