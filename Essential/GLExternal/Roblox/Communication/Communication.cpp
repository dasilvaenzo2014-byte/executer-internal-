#include "Communication.hpp"
#include "BridgeAuth.hpp"
#include "HttpLibrary.h"
#include "nlohmann/json.hpp"

void CBridge::Initialize()
{
	if (!BridgeAuth::PublishToken())
		Logger()->Error("Failed to write bridge token to " + BridgeAuth::TokenPath().string());

	std::thread([] {

		httplib::Server Bridge;

		Bridge.Post("/GLExecutor_ExecuteRequest", [](const httplib::Request& request, httplib::Response& response) {
			if (int deny = BridgeAuth::CheckHttpRequest(request)) {
				response.status = deny;
				response.set_content("Forbidden", "text/plain");
				return;
			}
			try {
				const std::string Script = request.body;
				if (!Script.empty()) {
					Execute(Script);
					response.status = 200;
					response.set_content("OK", "text/plain");
				} else {
					response.status = 400;
					response.set_content("Empty script", "text/plain");
				}
			}
			catch (const std::exception& ex)
			{
				Logger()->Error("Error receiving and executing script: " + std::string(ex.what()));
				response.status = 500;
				response.set_content("Internal error", "text/plain");
				return;
			}
			});

		Bridge.listen("127.0.0.1", 7646);
		BridgeAuth::RevokeToken();

	}).detach();
}
