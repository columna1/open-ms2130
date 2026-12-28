# SPDX-License-Identifier: MIT
"""tools/uvc_mode_matrix.py against a stand-in for v4l2-ctl: a mode that hangs is bad, and the next one
still runs; MJPEG modes without Pillow stop the run at its start."""
import os, stat, subprocess, sys, tempfile, unittest

TOOL = os.path.join(os.path.dirname(__file__), '..', 'tools', 'uvc_mode_matrix.py')
FAKE = r'''#!/usr/bin/env python3
import sys, time
a = ' '.join(sys.argv[1:])
if '--list-formats-ext' in a:
    print("\t[0]: 'YUYV' (YUYV 4:2:2)\n\t\tSize: Discrete 640x480\n\t\t\tInterval: Discrete 0.033s (30.000 fps)"
          "\n\t\tSize: Discrete 320x240\n\t\t\tInterval: Discrete 0.033s (30.000 fps)" + MJPG)
    sys.exit(0)
if 'width=640' in a and HANG: time.sleep(600)
w, h = (640, 480) if 'width=640' in a else (320, 240)
n = int(a.split('--stream-count=')[1].split()[0])
for i in range(n): print(f"cap dqbuf: 0 seq: {i} bytesused: {w * h * 2} ts: {100 + i / 30:.6f}")
if 'width=320' in a and EXIT1: sys.exit(1)
'''

MJPG_MODE = "\n\t[1]: 'MJPG' (Motion-JPEG, compressed)\n\t\tSize: Discrete 640x480\n\t\t\tInterval: Discrete 0.033s (30.000 fps)"

class ModeMatrix(unittest.TestCase):
    def run_tool(self, hang, *args, mjpg=False, exit1=False):
        with tempfile.TemporaryDirectory() as d:
            fake = os.path.join(d, 'v4l2-ctl')
            more = MJPG_MODE if mjpg else ''
            with open(fake, 'w') as f: f.write(FAKE.replace('HANG', str(bool(hang))).replace('MJPG', repr(more)).replace('EXIT1', str(exit1)))
            os.chmod(fake, os.stat(fake).st_mode | stat.S_IXUSR)
            env = dict(os.environ, PATH=d + os.pathsep + os.environ['PATH'], TMPDIR=d, UVC_MODE_TIMEOUT='1')
            if mjpg:        # a PC without Pillow
                os.mkdir(os.path.join(d, 'PIL'))
                with open(os.path.join(d, 'PIL', '__init__.py'), 'w') as f: f.write("raise ImportError('no Pillow here')\n")
                env['PYTHONPATH'] = d
            return subprocess.run([sys.executable, TOOL, *args], capture_output=True, text=True, env=env, timeout=60)

    def test_all_good(self):
        r = self.run_tool(False, '/dev/fake')
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(r.stdout.count('OK '), 2)

    def test_a_hung_mode_is_bad_and_the_next_one_runs(self):
        r = self.run_tool(True, '/dev/fake')
        self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
        self.assertIn('BAD YUYV 640x480 @30: no result in 1 s', r.stdout)
        self.assertIn('OK  YUYV 320x240 @30', r.stdout)
        self.assertIn('BAD total 1', r.stdout)
        self.assertNotIn('Traceback', r.stderr)

    def test_mjpeg_without_pillow_stops_before_the_first_mode(self):
        r = self.run_tool(False, '/dev/fake', mjpg=True)
        self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
        self.assertIn('need Pillow', r.stderr)
        self.assertEqual(r.stdout, '')
        self.assertNotIn('Traceback', r.stderr)

    def test_a_filter_without_mjpeg_needs_no_pillow(self):
        r = self.run_tool(False, '/dev/fake', 'YUYV', mjpg=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(r.stdout.count('OK '), 2)

    def test_a_failed_v4l2_ctl_is_bad_even_with_all_frames(self):
        r = self.run_tool(False, '/dev/fake', exit1=True)
        self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
        self.assertIn('OK  YUYV 640x480 @30', r.stdout)
        self.assertIn('BAD YUYV 320x240 @30: 90/90 frames', r.stdout)
        self.assertIn('v4l2-ctl exit 1', r.stdout)
        self.assertIn('BAD total 1', r.stdout)

    def test_no_argument(self):
        r = self.run_tool(False)
        self.assertEqual(r.returncode, 1)
        self.assertIn('usage:', r.stderr)
        self.assertNotIn('Traceback', r.stderr)


if __name__ == '__main__':
    unittest.main()
