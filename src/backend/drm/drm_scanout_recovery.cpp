#include "backend/drm/drm_scanout_recovery.h"

#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#include <utility>

namespace orbital::backend {

DrmScanoutTrial::DrmScanoutTrial(std::filesystem::path marker) : m_marker(std::move(marker))
{
}

DrmScanoutTrial::~DrmScanoutTrial()
{
    cancel();
}

bool DrmScanoutTrial::blocked() const
{
    std::error_code error;
    return !m_armed && std::filesystem::exists(std::filesystem::symlink_status(m_marker, error));
}

DrmScanoutTrial::Start DrmScanoutTrial::begin()
{
    if (m_armed)
        return Start::Ready;
    if (blocked() || !m_marker.is_absolute())
        return Start::Unavailable;
    if (m_proven)
        return Start::Ready;

    std::error_code error;
    const auto directory = m_marker.parent_path();
    std::filesystem::create_directories(directory, error);
    if (error)
        return Start::Unavailable;
    const int fd = open(m_marker.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0)
        return Start::Unavailable;
    m_armed = true;
    const bool synchronized = fsync(fd) == 0;
    close(fd);
    const int parent = open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    const bool directorySynchronized = parent >= 0 && fsync(parent) == 0;
    if (parent >= 0)
        close(parent);
    if (!synchronized || !directorySynchronized) {
        cancel();
        return Start::Unavailable;
    }
    return Start::Armed;
}

void DrmScanoutTrial::cancel()
{
    if (m_armed && (unlink(m_marker.c_str()) == 0 || errno == ENOENT))
        m_armed = false;
    interrupted();
}

void DrmScanoutTrial::presented(Time when)
{
    if (!m_armed)
        return;
    if (!m_firstPresentation)
        m_firstPresentation = when;
    if (when - *m_firstPresentation >= std::chrono::seconds(10)) {
        cancel();
        m_proven = !m_armed;
    }
}

bool DrmScanoutHealth::failed()
{
    if (suspended())
        return false;
    ++m_failures;
    return suspended();
}

void DrmScanoutHealth::presented()
{
    if (!suspended())
        m_failures = 0;
}

} // namespace orbital::backend
