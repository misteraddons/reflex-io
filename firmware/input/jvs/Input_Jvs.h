#pragma once

#include "../base/RZInputModule.h"

#ifdef ENABLE_INPUT_JVS
class RZInputJvs : public RZInputModule {
  public:
    RZInputJvs();

    const char* getUsbId() override;
    void configureBcdDeviceVersion() override;
    const char* getDescription() override;
    void setup() override;
    void setup2() override;
    bool poll() override;
};
#endif
