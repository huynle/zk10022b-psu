// The PSU's MCP server: the esp-device-core McpServer with the ZK10022B tools (psu_*) registered, followed by the generic OTA tools.
// serverInfo, the instructions text and the "output off is never refused" rule are the product's. No Arduino headers.
#pragma once
#include <cstddef>
#include <string>
#include "edc/mcp_ota_tools.h"
#include "edc/mcp_server.h"
#include "edc/ota_api.h"
#include "psu_controller.h"

struct PsuToolBinding {
    class PsuMcpServer* srv;
    int id;
};

class PsuMcpServer : public McpServer {
public:
    explicit PsuMcpServer(PsuController& ctl);
    ~PsuMcpServer() override;
    // The OTA service behind ota_status / ota_check / ota_update and psu_info.ota. Optional: without it the tools report ota_unavailable.
    void setOta(IOtaApi* o) { ota_ = o; otaTools_.setApi(o); }
    IOtaApi* otaApi() const { return ota_; }
    PsuController& controller() { return ctl_; }

private:
    PsuController& ctl_;
    IOtaApi* ota_ = nullptr;
    OtaMcpTools otaTools_;
    PsuToolBinding* bindings_ = nullptr;
    size_t nBindings_ = 0;
};
