// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

#pragma once

#include <cstdint>
#include <memory>

#include <QObject>

#include "krdp_export.h"

namespace KRdp
{

class RdpConnection;

/**
 * Streams desktop system audio from PipeWire (default sink monitor) to the
 * connected RDP client over FreeRDP's RDPSND audio playback channel.
 */
class KRDP_EXPORT AudioStream : public QObject
{
    Q_OBJECT

public:
    explicit AudioStream(RdpConnection *session);
    ~AudioStream() override;

    bool initialize(bool useStaticChannel);
    void close();

private:
    void startCapture(uint32_t sampleRate, uint16_t channels);
    void stopCapture();

    class Private;
    const std::unique_ptr<Private> d;
};

} // namespace KRdp
