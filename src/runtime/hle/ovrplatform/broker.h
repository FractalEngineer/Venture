#pragma once
#include "common/ipc.h"
#include "hle/ovrplatform/provider.h"
#include <mutex>

namespace venture::ovrplatform {
// Launcher-side private test broker: stable fake credentials, no Meta account.
class CredentialBroker {
public:
  CredentialBroker(AppIdentity, std::string account_key,
                   std::shared_ptr<SecretStore>,
                   std::shared_ptr<HttpTransport>);
  Error prepare(std::stop_token = {});
  venture::Json handle(const venture::Json &);

private:
  AppIdentity app_;
  std::string key_;
  std::mutex mutex_;
  Error prepare_locked(std::stop_token);
  venture::Json packet() const;
};
// The child provider has no vault/store reference and cannot load profile
// tokens.
std::shared_ptr<Provider> brokered_provider(AppIdentity,
                                            std::string account_key,
                                            std::shared_ptr<PipeChannel>,
                                            std::shared_ptr<HttpTransport>);
} // namespace venture::ovrplatform
