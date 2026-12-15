"""用隔离的小目录检查真实命令的退出码和违规定位，不修改项目头文件。"""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

CHECK = Path(__file__).resolve().parents[1] / "scripts/check_include_direction.py"


class GameIncludes(unittest.TestCase):
    def check_edge(self, src, dst, include, blocked):
        with tempfile.TemporaryDirectory() as tmp:
            for name in (src, dst):
                path = Path(tmp) / "game" / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.touch()
            (Path(tmp) / "game" / src).write_text('# include "' + include + '"\\n')
            result = subprocess.run([sys.executable, str(CHECK), tmp], stdout=subprocess.PIPE,
                                    universal_newlines=True)
            self.assertEqual(result.returncode, int(blocked), result.stdout)
            self.assertIn("new_disallowed_includes %d" % blocked, result.stdout)
            if blocked:
                self.assertIn("game/" + src + ":1", result.stdout)
                self.assertIn("game/" + dst, result.stdout)

    def test_forbidden_dependencies(self):
        self.check_edge("session/A.cpp", "logic/GameLogic.h", "GameLogic.h", True)
        self.check_edge("gamedb/rpc/A.hpp", "gateway/conn/C.h", "../../gateway/conn/C.h", True)
        self.check_edge("logic/A.cpp", "gateway/tcp/T.h", "game/gateway/tcp/T.h", True)
        self.check_edge("logic/A.h", "session/rpc/AuthServiceImpl.h", "AuthServiceImpl.h", True)
        self.check_edge("global/A.cc", "mail/brpc/MailBrpcServiceImpl.h",
                        "MailBrpcServiceImpl.h", True)

    def test_supported_dependencies(self):
        self.check_edge("logic/A.cpp", "gateway/push/GatewayPushClient.h",
                        "GatewayPushClient.h", False)
        self.check_edge("session/rpc/A.cpp", "session/rpc/AuthServiceImpl.h",
                        "AuthServiceImpl.h", False)
        self.check_edge("mail/A.cpp", "logic/rpc/GameLogicPush.h", "GameLogicPush.h", False)


if __name__ == "__main__":
    unittest.main()
