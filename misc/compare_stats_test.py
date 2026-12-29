import unittest
from unittest.mock import patch

import compare_stats


class CompareStatsTest(unittest.TestCase):
    def test_parse(self):
        output = [
            'ninja: no work to do.',
            'metric          \tcount \tavg (us) \ttotal (ms)',
            '.ninja parse    \t1     \t302.0   \t0.3',
            'node stat       \t1174  \t2.9     \t3.4',
            '',
            'path->node hash load 0.58 (1189 entries / 2048 buckets)',
        ]
        self.assertEqual(compare_stats.parse_stats(output), {
            '.ninja parse': (1, 302.0, 0.3),
            'node stat': (1174, 2.9, 3.4),
        })
        with self.assertRaises(ValueError):
            compare_stats.parse_stats(output[:2])

    def test_compare(self):
        # Metrics may be added, removed or reordered across revisions.
        before = [{'parse': (1, t, 0), 'old': (2, 1, 0)} for t in (1, 90, 3)]
        after = [{'new': (1, 0, 0), 'parse': (2, 4, 1)}] * 3
        rows = [row.split() for row in compare_stats.report(before, after)]
        self.assertIn(['parse', '1', '2', '3.0', '4.0', '0.0', '1.0', '+1.0'], rows)
        self.assertIn(['old', '2', '-', '1.0', '-', '0.0', '-', '-'], rows)
        self.assertIn(['new', '-', '1', '-', '0.0', '-', '0.0', '-'], rows)

    @patch('compare_stats.sample')
    def test_alternating_order(self, sample):
        sample.side_effect = range(6)
        runs = compare_stats.measure(['a', 'b'], 'out', ['all'], 2, None)
        self.assertEqual([c.args[0] for c in sample.call_args_list],
                         ['a', 'b', 'a', 'b', 'b', 'a'])
        self.assertEqual(runs, [[2, 5], [3, 4]])

    def test_missing_sample(self):
        self.assertEqual(compare_stats.summarize([{'x': (1, 2, 3)}, {}], 'x'),
                         (None, None, None))

    @patch('compare_stats.subprocess.run')
    @patch('compare_stats.subprocess.check_call')
    def test_failed_build(self, prepare, run):
        import subprocess
        run.return_value = subprocess.CompletedProcess(['ninja'], 1)
        with self.assertRaises(subprocess.CalledProcessError):
            compare_stats.sample('ninja', 'out', [], 'reset')
        prepare.assert_called_once_with(['reset'], cwd='out')
