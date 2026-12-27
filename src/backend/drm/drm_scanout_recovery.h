#pragma once

#include <chrono>
#include <filesystem>
#include <optional>

namespace orbital::backend {

// The marker belongs to a single connector, device pair and transfer path.
// Its existence suppresses an interrupted trial after process restart.
class DrmScanoutTrial
{
public:
    using Time = std::chrono::steady_clock::time_point;
    enum class Start { Ready, Armed, Unavailable };

    explicit DrmScanoutTrial(std::filesystem::path marker);
    ~DrmScanoutTrial();

    DrmScanoutTrial(const DrmScanoutTrial &) = delete;
    DrmScanoutTrial &operator=(const DrmScanoutTrial &) = delete;

    bool blocked() const;
    Start begin();
    void cancel();
    void interrupted() { m_firstPresentation.reset(); }
    void presented(Time when);

    const std::filesystem::path &marker() const { return m_marker; }

private:
    std::filesystem::path m_marker;
    bool m_armed = false;
    bool m_proven = false;
    std::optional<Time> m_firstPresentation;
};

class DrmScanoutHealth
{
public:
    // Returns true once, when the output should stop submitting work.
    bool failed();
    void presented();
    bool suspended() const { return m_failures >= 3; }

private:
    unsigned m_failures = 0;
};

} // namespace orbital::backend
