"""MCP and Matter-pairing endpoints keep the same management guards as the rest of the UI."""

from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[2]
PROVISIONING = (ROOT / "main/provisioning.cpp").read_text()


class ManagementGuards(unittest.TestCase):
    def test_mcp_post_runs_after_fault_and_origin(self):
        handle = PROVISIONING[PROVISIONING.index("esp_err_t handle(httpd_req_t* req) {") :]
        fault = handle.index('if (view.fault) return error(req, 503, "Storage unavailable");')
        origin = handle.index("if (!request_origin_allowed(req, view))")
        mcp = handle.index("mcp::handle_post(req)")
        self.assertLess(fault, origin)
        self.assertLess(origin, mcp)

    def test_mcp_requires_the_session_token(self):
        start = PROVISIONING.index('if (std::strcmp(req->uri, "/mcp") == 0) {')
        block = PROVISIONING[start : PROVISIONING.index("mcp::handle_post(req)", start)]
        self.assertIn("X-Setup-Token", block)
        self.assertIn("token_equal(view.lan_token", block)

    def test_matter_pairing_requires_an_open_window(self):
        start = PROVISIONING.index("esp_err_t send_matter_pairing")
        block = PROVISIONING[start : PROVISIONING.index("esp_err_t send_status", start)]
        self.assertIn("view.matter_window_open", block)
        self.assertIn("return error(req, 409", block)


if __name__ == "__main__":
    unittest.main()
