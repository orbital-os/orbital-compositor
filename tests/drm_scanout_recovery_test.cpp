#include "backend/drm/drm_scanout_recovery.h"

#include <filesystem>
#include <sys/wait.h>
#include <unistd.h>

#include <gtest/gtest.h>

#include "base/file.h"

namespace orbital::backend {
namespace {

using namespace std::chrono_literals;

TEST(DrmScanoutRecoveryTest, InterruptedTrialBlocksOnlyItsTransferPath)
{
    base::file::TemporaryDirectory state(std::filesystem::temp_directory_path());
    ASSERT_TRUE(state.isValid());
    const auto import = std::filesystem::path(state.path()) / "HDMI-A-1/import.pending";
    const pid_t child = fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        DrmScanoutTrial trial(import);
        _exit(trial.begin() == DrmScanoutTrial::Start::Armed ? 0 : 1);
    }
    int status = 0;
    ASSERT_EQ(waitpid(child, &status, 0), child);
    ASSERT_TRUE(WIFEXITED(status));
    ASSERT_EQ(WEXITSTATUS(status), 0);
    {
        DrmScanoutTrial restarted(import);
        EXPECT_TRUE(restarted.blocked());
        EXPECT_EQ(restarted.begin(), DrmScanoutTrial::Start::Unavailable);
        restarted.cancel();
    }
    EXPECT_TRUE(std::filesystem::exists(import));
    DrmScanoutTrial cpu(import.parent_path() / "cpu-copy.pending");
    EXPECT_FALSE(cpu.blocked());
    EXPECT_EQ(cpu.begin(), DrmScanoutTrial::Start::Armed);
}

TEST(DrmScanoutRecoveryTest, CleanTrialCancellationAllowsAnotherAttempt)
{
    base::file::TemporaryDirectory state(std::filesystem::temp_directory_path());
    ASSERT_TRUE(state.isValid());
    const auto marker = std::filesystem::path(state.path()) / "candidate.pending";
    {
        DrmScanoutTrial trial(marker);
        ASSERT_EQ(trial.begin(), DrmScanoutTrial::Start::Armed);
        EXPECT_EQ(trial.begin(), DrmScanoutTrial::Start::Ready);
        DrmScanoutTrial competing(marker);
        EXPECT_EQ(competing.begin(), DrmScanoutTrial::Start::Unavailable);
    }
    EXPECT_FALSE(std::filesystem::exists(marker));
    DrmScanoutTrial retry(marker);
    EXPECT_EQ(retry.begin(), DrmScanoutTrial::Start::Armed);
    retry.cancel();
    EXPECT_FALSE(std::filesystem::exists(marker));
}

TEST(DrmScanoutRecoveryTest, KeepsMarkerUntilPresentationIsStableForTenSeconds)
{
    base::file::TemporaryDirectory state(std::filesystem::temp_directory_path());
    ASSERT_TRUE(state.isValid());
    const auto marker = std::filesystem::path(state.path()) / "candidate.pending";
    DrmScanoutTrial trial(marker);
    ASSERT_EQ(trial.begin(), DrmScanoutTrial::Start::Armed);
    const auto start = DrmScanoutTrial::Time();
    trial.presented(start);
    trial.presented(start + 9s);
    EXPECT_TRUE(std::filesystem::exists(marker));
    trial.interrupted();
    trial.presented(start + 10s);
    EXPECT_TRUE(std::filesystem::exists(marker));
    trial.presented(start + 20s);
    EXPECT_FALSE(std::filesystem::exists(marker));
    EXPECT_EQ(trial.begin(), DrmScanoutTrial::Start::Ready);
    EXPECT_FALSE(std::filesystem::exists(marker));
}

TEST(DrmScanoutRecoveryTest, RefusesTrialWhenMarkerCannotBeWritten)
{
    base::file::TemporaryDirectory state(std::filesystem::temp_directory_path());
    ASSERT_TRUE(state.isValid());
    base::file::TemporaryFile file(state.path());
    ASSERT_TRUE(file.isValid());
    DrmScanoutTrial trial(std::filesystem::path(file.path()) / "candidate.pending");
    EXPECT_EQ(trial.begin(), DrmScanoutTrial::Start::Unavailable);
}

TEST(DrmScanoutRecoveryTest, ARealPresentationResetsFailuresBeforeSuspension)
{
    DrmScanoutHealth health;
    EXPECT_FALSE(health.failed());
    EXPECT_FALSE(health.failed());
    health.presented();
    EXPECT_FALSE(health.failed());
    EXPECT_FALSE(health.failed());
    EXPECT_TRUE(health.failed());
    EXPECT_TRUE(health.suspended());
    health.presented(); // A late flip cannot re-enable the failed output.
    EXPECT_TRUE(health.suspended());
    EXPECT_FALSE(health.failed());
}

} // namespace
} // namespace orbital::backend
