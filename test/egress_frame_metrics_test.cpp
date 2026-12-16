#include "AoiEvidence.h"
#include "PushBatchEstimate.h"

#include <iostream>
#include <sstream>
#include <string>

namespace {

int fails = 0;

void Expect(bool c, const char *m) {
    if (!c) {
        std::cerr << "FAIL: " << m << "\n";
        ++fails;
    }
}

bool Has(const std::string &s, const char *part) { return s.find(part) != std::string::npos; }

}  // namespace

int main() {
    push_estimate::Window w;
    Expect(!w.Observe(1, 0, 500, false), "first frame starts group");
    Expect(w.Observe(1, 500, 500, false), "same connection");
    Expect(w.Observe(1, 1000, 400, false), "exact time and size");
    Expect(!w.Observe(1, 1000, 1, false), "capacity");
    Expect(!w.Observe(2, 1000, 1, false), "different connection");
    Expect(!w.Observe(2, 2001, 1, false), "deadline");
    Expect(!w.Observe(2, 2002, 1, true) && !w.Observe(2, 2003, 1, false), "urgent barrier");
    Expect(!w.Observe(2, 2004, 513, false), "large frame barrier");
    AoiResetEvidenceForTest();
    {
        std::ostringstream empty;
        AoiEvidenceWritePrometheus(empty);
        const std::string text = empty.str();
        Expect(!Has(text, "lunaserver_move_frame_events{quantile="), "empty event quantile omitted");
        Expect(!Has(text, "lunaserver_move_frame_events_count"), "empty event count omitted");
        Expect(!Has(text, "lunaserver_move_frame_payload_bytes{quantile="), "empty payload quantile omitted");
        Expect(Has(text, "lunaserver_tx_frames_by_frame{frame=\"move\"} 0"), "move frame counter stays present");
    }
    for (auto stage : {AoiMoveStage::IngressFence, AoiMoveStage::WorkerFence,
                       AoiMoveStage::MapQueue, AoiMoveStage::MapHandle,
                       AoiMoveStage::MapRoundTrip, AoiMoveStage::WorkerBusy}) {
        AoiNoteMoveStage(stage, 20000, false, false);
        AoiNoteMoveStage(stage, 20001, false, false);
    }
    std::ostringstream stages;
    AoiEvidenceWritePrometheus(stages);
    for (const char *name : {"ingress_fence", "worker_fence", "map_queue", "map_handle",
                             "map_round_trip", "worker_busy"}) {
        const auto label = std::string("{stage=\"") + name + "\",parked=\"na\"";
        Expect(stages.str().find(label + ",le=\"20000\"} 1\n") != std::string::npos, name);
        Expect(stages.str().find(label + "} 2\n") != std::string::npos, name);
    }
    AoiNoteMoveFrameSample(1, 80);
    AoiNoteMoveFrameSample(1, 82);
    AoiNoteMoveFrameSample(4, 200);
    std::ostringstream os;
    AoiEvidenceWritePrometheus(os);
    const std::string text = os.str();
    Expect(Has(text, "lunaserver_move_frame_events{quantile=\"0.5\"} 1"), "event p50");
    Expect(Has(text, "lunaserver_move_frame_events_count 3"), "event sample count");
    Expect(Has(text, "lunaserver_move_frame_payload_bytes{quantile=\"0.5\"} 82"), "payload p50");
    Expect(Has(text, "lunaserver_move_frame_payload_bytes_count 3"), "payload sample count");
    Expect(Has(text, "lunaserver_tx_frames_by_frame{frame=\"move\"} 0"),
           "frame sample does not invent tx frames");
    if (fails != 0) {
        std::cerr << fails << " failed\n";
        return 1;
    }
    std::cout << "OK egress_frame_metrics_test\n";
    return 0;
}
