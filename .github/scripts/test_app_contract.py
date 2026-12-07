"""The App contract (server/api/app-contract.json) must match the core's routes."""
import tempfile
import unittest
from pathlib import Path

import app_contract


FIXTURE = r'''
app.registerHandler("/api/a", [](Req, CB&& cb) {
    jsonReply(ok(J{{"host", h}, {"nested", J{{"inner", 1}}}}), std::move(cb));  // "fake)" paren
}, {drogon::Get, drogon::Put});
app.registerHandler("/api/b/{1}", [](Req, CB&& cb, const std::string& id) {
    char c = ')'; (void)c;
}, {drogon::Delete});
app.registerHandlerViaRegex("/api/files/(.+)", [](Req, CB&& cb, std::string p) {}, {drogon::Get});
'''


class AppContractTests(unittest.TestCase):
    def fixture_routes(self):
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "routes.cpp").write_text(FIXTURE, encoding="utf-8")
            return app_contract.registered_routes(Path(tmp))

    def test_checker_reports_each_kind_of_drift(self):
        routes = self.fixture_routes()
        self.assertEqual({(r.path, frozenset(r.methods)) for r in routes}, {
            ("/api/a", frozenset({"GET", "PUT"})),
            ("/api/b/{1}", frozenset({"DELETE"})),
            ("/api/files/(.+)", frozenset({"GET"})),
        })
        contract = {
            "models": {
                "A": {"fields": {"host": "string", "nested": "Inner", "gone": "int"}},
                "Inner": {"fields": {"inner": "int", "missing": "bool"}},
            },
            "endpoints": [
                {"path": "/api/a", "methods": ["GET", "POST"], "response": "A"},
                {"path": "/api/b/{id}", "methods": ["DELETE"]},
                {"path": "/api/files/{}", "methods": ["GET"]},
                {"path": "/api/none", "methods": ["GET"]},
            ],
        }
        self.assertEqual(sorted(app_contract.check(contract, routes)), sorted([
            "POST /api/a: the core route accepts only ['GET', 'PUT']",
            "/api/a: response field 'gone' of A is not produced by the handler",
            "/api/a: response field 'missing' of Inner is not produced by the handler",
            "/api/none: the core registers no such route",
        ]))

    def test_contract_matches_core_routes(self):
        problems = app_contract.check(app_contract.load_contract(), app_contract.registered_routes())
        self.assertEqual(problems, [], "Update server/api/app-contract.json together with the "
                         "Dice-Next-App models, or keep the route/field the App relies on")


if __name__ == "__main__":
    unittest.main()
