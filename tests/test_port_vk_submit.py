"""Exercise both Vulkan fence waits with a slow submission thread, without a GPU, display or disc."""

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

DRIVER = r"""
#include <assert.h>
#include "gpu_vk.c"

void Port_Fatal(int code, const char *msg) { fprintf(stderr, "%s\n", msg); exit(code); }

/* Model the Windows driver that did not wait for a submission on a reset fence. */
static int ready[FRAMES];
static int failure, waits, submits;

static VkResult queue(VkQueue q, uint32_t n, const VkSubmitInfo *info, VkFence fence) {
    struct timespec delay = {0, 10000000};
    nanosleep(&delay, NULL);
    if (failure == 1) return VK_ERROR_DEVICE_LOST;
    submits++;
    __atomic_store_n((int *)fence, 1, __ATOMIC_RELEASE);
    return VK_SUCCESS;
}
static VkResult wait_fence(VkDevice d, uint32_t n, const VkFence *f, VkBool32 all, uint64_t timeout) {
    assert(__atomic_load_n((int *)*f, __ATOMIC_ACQUIRE) && "wait before queue submission");
    waits++;
    return failure == 2 ? VK_TIMEOUT : VK_SUCCESS;
}
static VkResult reset_fence(VkDevice d, uint32_t n, const VkFence *f) {
    __atomic_store_n((int *)*f, 0, __ATOMIC_RELEASE);
    return VK_SUCCESS;
}
static VkResult reset_cmd(VkCommandBuffer c, VkCommandBufferResetFlags flags) { return VK_SUCCESS; }
static VkResult reset_pool(VkDevice d, VkDescriptorPool pool, VkDescriptorPoolResetFlags flags) { return VK_SUCCESS; }
static VkResult begin(VkCommandBuffer c, const VkCommandBufferBeginInfo *info) { return VK_SUCCESS; }
static VkResult end(VkCommandBuffer c) { return VK_SUCCESS; }

int main(int argc, char **argv) {
    vkQueueSubmit = queue;
    vkWaitForFences = wait_fence;
    vkResetFences = reset_fence;
    vkResetCommandBuffer = reset_cmd;
    vkResetDescriptorPool = reset_pool;
    vkBeginCommandBuffer = begin;
    vkEndCommandBuffer = end;
    for (int i = 0; i < FRAMES; ++i) {
        ready[i] = 1;
        sFrame[i].fence = (VkFence)&ready[i];
    }
    sub_start();
    assert(sSubOn == atoi(getenv("TTT_VK_THREAD")));
    frame_begin();
    failure = atoi(argv[2]);
    int readback = atoi(argv[1]);
    int jobs = readback ? 1 : SUB_JOBS + FRAMES;
    for (int i = 0; i < jobs; ++i) submit(readback);
    sub_stop();
    assert(submits == jobs && waits == 1 + jobs + readback);
    return 0;
}
"""


@unittest.skipUnless(shutil.which("cc"), "a host C compiler required")
class Submission(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.exe = Path(tmp.name) / "submit"
        subprocess.run(
            [
                "cc",
                "-std=gnu99",
                "-pthread",
                "-Iport/src",
                "-Ithird_party/vulkan-headers/include",
                "-x",
                "c",
                "-",
                "-o",
                str(cls.exe),
            ],
            input=DRIVER,
            text=True,
            cwd=ROOT,
            check=True,
        )

    def run_case(self, thread, readback, fail=0):
        return subprocess.run(
            [str(self.exe), str(readback), str(fail)],
            timeout=5,
            capture_output=True,
            text=True,
            env={**os.environ, "TTT_VK_THREAD": str(thread)},
        )

    def test_submit_before_readback_and_slot_reuse(self):
        for thread in (0, 1):
            for readback in (0, 1):
                with self.subTest(thread=thread, readback=readback):
                    r = self.run_case(thread, readback)
                    self.assertEqual(r.returncode, 0, r.stderr)

    def test_failed_submission_or_wait_does_not_recycle_the_slot(self):
        for fail, operation in ((1, "vkQueueSubmit (VkResult -4)"), (2, "vkWaitForFences (VkResult 2)")):
            for thread in (0, 1):
                with self.subTest(operation=operation, thread=thread):
                    r = self.run_case(thread, 1, fail)
                    self.assertEqual(r.returncode, 1, r.stderr)
                    self.assertIn(operation, r.stderr)
