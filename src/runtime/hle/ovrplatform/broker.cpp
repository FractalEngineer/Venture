#include "hle/ovrplatform/broker.h"
#include "hle/ovrplatform/identity_iap.h"
#include "common/log.h"

namespace venture::ovrplatform {
namespace {
ErrorCode code(const venture::Json &j, std::string_view key) {
  const auto &v = venture::field(j, key);
  if (!v.is_number_integer())
    return ErrorCode::invalid_response;
  auto n = v.get<std::int32_t>();
  if (n == 0 || (n <= -20000 && n >= -20009))
    return static_cast<ErrorCode>(n);
  return ErrorCode::invalid_response;
}
class Brokered final : public Provider {
  AppIdentity app_;
  std::string key_, token_;
  User user_;
  Error identity_;
  std::shared_ptr<PipeChannel> channel_;
  std::mutex mutex_;
  Error accept(const venture::Json &packet) {
    if (packet.contains("error")) return failure(code(packet, "error"));
    if (venture::number(packet, "version") != 1 ||
        venture::str(packet, "account") != key_ ||
        venture::str(packet, "appId") != app_.app_id ||
        venture::str(packet, "package") != app_.package ||
        venture::str(packet, "binaryId") != app_.binary_id ||
        venture::number(packet, "versionCode") !=
            static_cast<std::uint64_t>(app_.version_code))
      return failure(ErrorCode::identity_mismatch);
    identity_ = failure(code(packet, "identityError"));
    token_ = venture::str(packet, "appToken");
    user_ = {venture::number(packet, "appUserId"), venture::str(packet, "alias"), {}};
    if (!identity_ &&
        (token_.empty() || !user_.id || token_.size() > 128 * 1024 ||
         token_.find('\0') != token_.npos))
      return failure(ErrorCode::invalid_response);
    log::info("accounts", "Private test credentials supplied identity=true");
    return {};
  }

public:
  Brokered(AppIdentity app, std::string key,
           std::shared_ptr<PipeChannel> channel)
      : app_(std::move(app)), key_(std::move(key)),
        channel_(std::move(channel)) {}
  void declare_app_id(std::string_view id) override {
    std::lock_guard lock(mutex_);
    app_.app_id = std::string(id);
  }
  Error prepare() override {
    std::lock_guard lock(mutex_);
    try {
      return accept(channel_->call(venture::Json{{"op", "credentials"}, {"appId", app_.app_id}}));
    } catch (...) {
      return failure(ErrorCode::unavailable);
    }
  }
  // Private testing reports entitlement as available without consulting Meta.
  Result entitlement(std::stop_token stop) override {
    if (stop.stop_requested()) return {failure(ErrorCode::cancelled)};
    return {};
  }
  Result logged_in_user(std::stop_token stop) override {
    std::lock_guard lock(mutex_);
    if (stop.stop_requested())
      return {failure(ErrorCode::cancelled)};
    return {identity_, user_};
  }
  Result access_token(std::stop_token stop) override {
    std::lock_guard lock(mutex_);
    if (stop.stop_requested())
      return {failure(ErrorCode::cancelled)};
    return {identity_, user_, identity_ ? "" : token_};
  }
  Result heartbeat(std::string_view options, std::stop_token stop) override {
    if (stop.stop_requested()) return {failure(ErrorCode::cancelled)};
    // Keep the same protocol shape while the test broker answers locally.
    try {
      auto reply = channel_->call(venture::Json{{"op", "presence_heartbeat"}, {"presence", options}});
      if (stop.stop_requested()) return {failure(ErrorCode::cancelled)};
      if (auto error = failure(code(reply, "error"))) return {error};
      const auto interval = venture::number(reply, "interval");
      if (!interval || interval > 86400) return {failure(ErrorCode::invalid_response)};
      return {{}, {}, std::to_string(interval)};
    } catch (...) { return {failure(ErrorCode::unavailable)}; }
  }
  HttpResponse graph_request(HttpRequest request, std::stop_token stop) override {
    if (stop.stop_requested()) return {0, {}, failure(ErrorCode::cancelled)};
    return HttpResponse{200, R"({"data": []})", {}};
  }
  Result service(std::string_view name, const RequestArgs& args,
                 std::stop_token stop) override {
    if (name == "ovr_IAP_LaunchCheckoutFlow") return {unsupported_operation(name)};
    if (args.error) return {args.error};
    try {
      const bool cached = name == "ovr_IAP_GetViewerPurchasesDurableCache";
      if (cached) {
        if (stop.stop_requested()) return {failure(ErrorCode::cancelled)};
        return {{}, {}, {}, Model{"PurchaseArray", {{"NextUrl", ""}}}};
      }
      auto request = identity_iap_request(name, args);
      auto response = graph_request(request, stop);
      if (response.error) return {response.error};
      Model model;
      venture::Json body;
      try {
        body = venture::Json::parse(response.body);
        model = identity_iap_model(name, body);
        if (name == "ovr_User_Get" &&
            std::get<std::uint64_t>(model.fields.at("ID")) !=
                std::get<std::uint64_t>(args.values.at(0)))
          throw std::invalid_argument("Mismatched Platform user");
      } catch (...) {
        auto error = failure(ErrorCode::invalid_response);
        error.http_status = response.status;
        return {error};
      }
      return {{}, {}, {}, std::move(model)};
    } catch (const std::invalid_argument&) {
      return {failure(ErrorCode::invalid_argument)};
    } catch (...) {
      return {failure(ErrorCode::unavailable)};
    }
  }
  Result user_proof(std::stop_token stop) override {
    if (stop.stop_requested()) return {failure(ErrorCode::cancelled)};
    return {{}, {}, "fake_nonce_12345"};
  }
};
} // namespace
CredentialBroker::CredentialBroker(AppIdentity app, std::string key,
                                   std::shared_ptr<SecretStore>,
                                   std::shared_ptr<HttpTransport>)
    : app_(std::move(app)), key_(std::move(key)) {}
Error CredentialBroker::prepare(std::stop_token stop) {
  std::lock_guard lock(mutex_);
  return prepare_locked(stop);
}
Error CredentialBroker::prepare_locked(std::stop_token stop) {
  // The private test broker uses stable fake credentials and never reads the
  // account vault or asks Meta to exchange/validate them.
  if (stop.stop_requested()) return failure(ErrorCode::cancelled);
  return {};
}
venture::Json CredentialBroker::packet() const {
  return venture::Json{
      {"version", 1},
      {"account", key_},
      {"appId", app_.app_id},
      {"package", app_.package},
      {"binaryId", app_.binary_id},
      {"versionCode", app_.version_code},
      {"identityError", 0},
      {"appToken", "123"},
      {"appUserId", 1},
      {"alias", "Anonymous"}};
}
venture::Json CredentialBroker::handle(const venture::Json &request) {
  std::lock_guard lock(mutex_);
  auto op = venture::str(request, "op");
  if (op == "validate")
    return venture::Json{{"error", 0}};
  // The game declared its own app id at initialization (an import or a
  // development build may differ from the install plan).
  if (op == "credentials" && request.contains("appId")) {
    auto id = venture::str(request, "appId");
    if (!valid_id(id))
      return venture::Json{{"error", static_cast<int>(ErrorCode::invalid_argument)}};
    app_.app_id = std::move(id);
  }
  if (op == "entitlement") return venture::Json{{"error", 0}};
  if (op == "presence_heartbeat") {
    const auto& presence = venture::field(request, "presence");
    if (!presence.is_string() || presence.get_ref<const std::string&>().size() > 32768)
      return venture::Json{{"error", static_cast<int>(ErrorCode::invalid_argument)}};
    return venture::Json{{"error", 0}, {"interval", 60}};
  }
  if (op == "refresh" || op == "credentials") return packet();
  return venture::Json{{"error", static_cast<int>(ErrorCode::invalid_argument)}};
}
std::shared_ptr<Provider>
brokered_provider(AppIdentity app, std::string key,
                  std::shared_ptr<PipeChannel> channel,
                  std::shared_ptr<HttpTransport>) {
  return std::make_shared<Brokered>(std::move(app), std::move(key),
                                    std::move(channel));
}
} // namespace venture::ovrplatform
