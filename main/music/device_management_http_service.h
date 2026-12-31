#pragma once

namespace DeviceManagementHttpService {

bool Start();
void Stop();
void NotifyActivity();
void CheckIdle();

}  // namespace DeviceManagementHttpService
