#pragma once

#include "../../AVR_Code/USB_BULK_TEST/src/aio_progress.h"
#include <atomic>
#include <cstdint>

// The ingest thread observes one header per millisecond. The GUI only
// reads the result. A short interruption during mode setup or a single
// identical pair of DMA counts is not evidence of a wedged board.
class AcquisitionWatchdog {
public:
    void observe(uint8_t marker) {
        if (!(marker & AIO_DMA_IDLE)) {
            reset();
        } else if (idle_ < threshold) {
            ++idle_;
        }
    }

    void reset() { idle_ = 0; }
    bool stalled() const { return idle_ >= threshold; }

private:
    static constexpr unsigned threshold = 2000;
    std::atomic<unsigned> idle_{0};
};
