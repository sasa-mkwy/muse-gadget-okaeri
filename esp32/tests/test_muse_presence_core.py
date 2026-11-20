"""Local (2026-11-10): when the owner comes back to the room (muse_presence_core.c),
run round by round on the host. Signal levels follow the 2026-11-10
measurements: desk about -66, far side of the room -75, hallway -80, next room
-85, downstairs nothing."""

import os
import shlex
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / 'components/muse'
TESTS = ROOT / 'tests'
CC = shlex.split(os.environ.get('CC', 'cc'))
FLAGS = ['-O1', '-g', '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-Wall', '-Wextra', '-Werror']

ROUND = 5
HOUR = 3600
DESK, FAR, HALL, NEXT = -66, -75, -80, -85


class PresenceCore(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.exe = Path(cls.tmp.name) / 'presence'
        r = subprocess.run(CC + FLAGS + ['-I', str(MUSE), str(TESTS / 'muse_presence_core_harness.c'),
                                         str(MUSE / 'muse_presence_core.c'), '-o', str(cls.exe)],
                           capture_output=True, text=True)
        if r.returncode:
            raise AssertionError(r.stdout + r.stderr)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_rounds(self, rounds):
        """rounds: (seconds, home, dBm or None). Returns {seconds: away} for greetings."""
        text = ''.join(f'{t} {int(h)} {"none" if d is None else d}\n' for t, h, d in rounds)
        r = subprocess.run([str(self.exe)], input=text, capture_output=True, text=True, check=True)
        out = [int(x) for x in r.stdout.split()]
        self.assertEqual(len(out), len(rounds))
        return {rounds[i][0]: v for i, v in enumerate(out) if v}

    @staticmethod
    def span(start, secs, dbm, home=True):
        return [(t, home, dbm) for t in range(start, start + secs, ROUND)]

    def test_back_at_the_desk_after_three_hours(self):
        rounds = self.span(0, 600, DESK) + self.span(600, 3 * HOUR, None) + self.span(600 + 3 * HOUR, 120, DESK)
        greets = self.run_rounds(rounds)
        self.assertEqual(len(greets), 1)
        (t, away), = greets.items()
        back = 600 + 3 * HOUR
        self.assertEqual(away, back - 595)            # from the last round heard near
        self.assertTrue(back + 15 <= t <= back + 30)  # once 4 of 6 rounds are strong

    def test_short_absence_is_not_greeted(self):
        rounds = self.span(0, 600, DESK) + self.span(600, HOUR, None) + self.span(600 + HOUR, 120, DESK)
        self.assertEqual(self.run_rounds(rounds), {})

    def test_far_side_of_the_room_counts_as_here(self):
        # Hours on the far side of the room, then to the desk: never away.
        rounds = self.span(0, 3 * HOUR, FAR) + self.span(3 * HOUR, 120, DESK)
        self.assertEqual(self.run_rounds(rounds), {})

    def test_next_room_and_downstairs_are_away(self):
        rounds = (self.span(0, 60, DESK) + self.span(60, HOUR, NEXT) + self.span(60 + HOUR, 2 * HOUR, None)
                  + self.span(60 + 3 * HOUR, 120, DESK))
        self.assertEqual(len(self.run_rounds(rounds)), 1)

    def test_passing_in_the_hallway_neither_greets_nor_ends_the_absence(self):
        t0 = 3 * HOUR
        rounds = (self.span(0, 60, DESK) + self.span(60, t0, None)
                  + self.span(60 + t0, 30, HALL)                 # walks by
                  + self.span(90 + t0, 20 * 60, None)            # downstairs again
                  + self.span(90 + t0 + 20 * 60, 120, DESK))     # then comes in
        greets = self.run_rounds(rounds)
        self.assertEqual(len(greets), 1)
        (_, away), = greets.items()
        self.assertGreater(away, t0 + 20 * 60)   # counted from before the walk-by

    def test_one_flicker_is_not_enough(self):
        rounds = (self.span(0, 60, DESK) + self.span(60, 3 * HOUR, None)
                  + [(60 + 3 * HOUR, True, DESK)] + self.span(65 + 3 * HOUR, 120, NEXT))
        self.assertEqual(self.run_rounds(rounds), {})

    def test_hallway_then_desk_within_minutes_greets(self):
        t0 = 3 * HOUR
        rounds = (self.span(0, 60, DESK) + self.span(60, t0, None)
                  + self.span(60 + t0, 60, HALL) + self.span(120 + t0, 120, DESK))
        self.assertEqual(len(self.run_rounds(rounds)), 1)

    def test_out_together_is_not_an_absence(self):
        # The gadget leaves home with its owner for hours, then both come back.
        rounds = (self.span(0, 60, DESK) + self.span(60, 4 * HOUR, None, home=False)
                  + self.span(60 + 4 * HOUR, 120, DESK))
        self.assertEqual(self.run_rounds(rounds), {})

    def test_back_to_the_far_side_then_the_desk_much_later(self):
        # Review: back after 3 h to the far side, an hour there, then the
        # desk. They were back long before; no greeting with an inflated absence.
        t0 = 60 + 3 * HOUR
        rounds = (self.span(0, 60, DESK) + self.span(60, 3 * HOUR, None)
                  + self.span(t0, HOUR, FAR) + self.span(t0 + HOUR, 120, DESK))
        self.assertEqual(self.run_rounds(rounds), {})

    def test_a_short_wifi_drop_while_away_keeps_the_absence(self):
        # Review: the router restarts while the owner is out; it isn't "out together".
        rounds = (self.span(0, 60, DESK) + self.span(60, HOUR, None)
                  + self.span(60 + HOUR, 60, None, home=False)
                  + self.span(120 + HOUR, 2 * HOUR, None) + self.span(120 + 3 * HOUR, 120, DESK))
        greets = self.run_rounds(rounds)
        self.assertEqual(len(greets), 1)
        (_, away), = greets.items()
        self.assertGreater(away, 3 * HOUR)

    def test_greets_once_per_return(self):
        rounds = self.span(0, 60, DESK) + self.span(60, 3 * HOUR, None) + self.span(60 + 3 * HOUR, HOUR, DESK)
        self.assertEqual(len(self.run_rounds(rounds)), 1)

    def test_boot_does_not_greet(self):
        self.assertEqual(self.run_rounds(self.span(0, 120, DESK)), {})

    def may_greet(self, calls):
        """calls: (seconds, local hour). Returns the answers."""
        text = ''.join(f'G {t} {h}\n' for t, h in calls)
        r = subprocess.run([str(self.exe)], input=text, capture_output=True, text=True, check=True)
        return [int(x) for x in r.stdout.split()]

    def test_quiet_from_two_to_seven(self):
        day = 24 * HOUR
        self.assertEqual(self.may_greet([(10 * HOUR, 1), (10 * HOUR + day, 2), (10 * HOUR + 2 * day, 6),
                                         (10 * HOUR + 3 * day, 7), (10 * HOUR + 4 * day, 23)]),
                         [1, 0, 0, 1, 1])

    def test_unknown_clock_skips_only_the_hours(self):
        self.assertEqual(self.may_greet([(10 * HOUR, -1), (13 * HOUR, -1), (16 * HOUR, -1), (19 * HOUR, -1)]),
                         [1, 1, 1, 0])

    def test_three_a_day(self):
        t = 10 * HOUR
        calls = [(t, 12), (t + 3 * HOUR, 15), (t + 6 * HOUR, 18), (t + 9 * HOUR, 21),   # 4th refused
                 (t + 24 * HOUR, 12), (t + 25 * HOUR, 13)]                              # a day on: room again
        self.assertEqual(self.may_greet(calls), [1, 1, 1, 0, 1, 0])

    def test_refused_greetings_do_not_count(self):
        t = 10 * HOUR
        calls = [(t, 3), (t + HOUR, 4), (t + 2 * HOUR, 12), (t + 3 * HOUR, 13), (t + 4 * HOUR, 14)]
        self.assertEqual(self.may_greet(calls), [0, 0, 1, 1, 1])


if __name__ == '__main__':
    unittest.main()
