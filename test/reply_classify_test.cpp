#include "AoiEvidence.h"
#include "ReplyTraffic.h"

#include <cstring>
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

}  // namespace

int main() {
    AoiResetEvidenceForTest();
    game::GameResponse g;
    g.mutable_combat_damage();
    Expect(reply_traffic::CanBatch(g), "ordinary damage push");
    g.mutable_combat_damage()->set_target_killed(true);
    Expect(!reply_traffic::CanBatch(g), "kill is urgent");
    g.mutable_combat_damage()->set_target_killed(false);
    g.set_seq(3);
    Expect(!reply_traffic::CanBatch(g), "response bypasses batching");
    Expect(reply_traffic::Classify(g) == reply_traffic::Damage, "direct damage");
    g.set_seq(0);
    g.mutable_server_push()->set_message_type("combat.damage.v1");
    g.mutable_server_push()->set_reliable(true);
    Expect(!reply_traffic::CanBatch(g), "reliable envelope bypasses batching");
    reply_traffic::Note(reply_traffic::Classify(g), 42, true);
    reply_traffic::Note(reply_traffic::Classify(g), 80, false);
    g.mutable_server_push()->set_message_type("arbitrary");
    Expect(reply_traffic::Classify(g) == reply_traffic::Push, "bounded fallback");
    std::ostringstream check;
    AoiEvidenceWritePrometheus(check);
    Expect(check.str().find("reply_bytes_total{kind=\"damage\"} 42\n") != std::string::npos,
           "do not charge rejected bytes");
    Expect(check.str().find("reply_failures_total{kind=\"damage\"} 1\n") != std::string::npos,
           "failed attempt");
    AoiResetEvidenceForTest();
    AoiNoteTxBytes(AoiWriteFrame::MoveReply, 77, 1);
    AoiNoteTxBytes(AoiWriteFrame::Heartbeat, 40, 1);
    AoiNoteTxBytes(AoiWriteFrame::Reply, 50, 1);
    AoiNoteMoveRequest("ok", 9);
    AoiNoteMoveRequest("stale_seq", 9);
    AoiNoteHeartbeatRequest();
    std::ostringstream os;
    AoiEvidenceWritePrometheus(os);
    const std::string t = os.str();
    Expect(t.find("lunaserver_tx_frames_by_frame{frame=\"move_reply\"} 1") != std::string::npos,
           "move_reply frame counter");
    Expect(t.find("lunaserver_tx_frames_by_frame{frame=\"heartbeat\"} 1") != std::string::npos,
           "heartbeat frame counter");
    Expect(t.find("lunaserver_tx_frames_by_frame{frame=\"reply\"} 1") != std::string::npos,
           "reply stays for non-move control");
    Expect(t.find("lunaserver_move_requests_total{result=\"ok\"} 1") != std::string::npos, "move ok");
    Expect(t.find("lunaserver_move_requests_total{result=\"stale_seq\"} 1") != std::string::npos,
           "move stale");
    Expect(t.find("lunaserver_heartbeat_requests_total 1") != std::string::npos, "heartbeat req");
    Expect(std::strcmp(AoiWriteFrameName(AoiWriteFrame::MoveReply), "move_reply") == 0, "name");
    if (fails) {
        std::cerr << fails << " failed\n";
        return 1;
    }
    std::cout << "OK reply_classify_test\n";
    return 0;
}
