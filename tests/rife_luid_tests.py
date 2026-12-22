"""Exercise NVIDIA adapter identity without launching GPU work."""
import ctypes as C
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / "python/rife"), str(ROOT / "tools")]
import gpu_memory
import precompile_rife
import worker


class AdapterTests(unittest.TestCase):
    def test_exact_native_bytes(self):
        for luid in (131125, 53, 119243, 0x8000000000000100, 0xff000000000000ff):
            with self.subTest(luid=luid), patch.object(C, "WinDLL") as dll:
                def fill(identity, mask, device):
                    self.assertEqual(device, 7)
                    identity[:] = luid.to_bytes(8, "little")
                    return 0
                dll.return_value.cuDeviceGetLuid.side_effect = fill
                self.assertEqual(gpu_memory.cuda_device_luid(7), luid)

    def test_driver_error_does_not_match_zero(self):
        with patch.object(C, "WinDLL") as dll:
            dll.return_value.cuDeviceGetLuid.return_value = 101
            with self.assertRaisesRegex(RuntimeError, "101"):
                gpu_memory.cuda_device_luid(0)

    def test_precompile_keeps_distinct_adapters(self):
        ok = worker.cu.CUresult.CUDA_SUCCESS
        with patch.object(worker.cu, "cuInit", return_value=(ok,)), \
             patch.object(worker.cu, "cuDeviceGet", side_effect=lambda i: (ok, i)), \
             patch.object(worker.torch.cuda, "device_count", return_value=2), \
             patch.object(gpu_memory, "cuda_device_luid", side_effect=[53, 131125]):
            self.assertEqual(precompile_rife.cuda_adapters(), {53: 0, 131125: 1})

    def test_worker_must_not_fall_back_to_wrong_adapter(self):
        ok = worker.cu.CUresult.CUDA_SUCCESS
        with patch.object(worker.cu, "cuInit", return_value=(ok,)), \
             patch.object(worker.cu, "cuDeviceGet", return_value=(ok, 0)), \
             patch.object(worker.torch.cuda, "device_count", return_value=1), \
             patch.object(worker, "cuda_device_luid", return_value=131125):
            with self.assertRaisesRegex(RuntimeError, "No CUDA device matches"):
                worker.Runner().select_device(53)


if __name__ == "__main__":
    unittest.main()
