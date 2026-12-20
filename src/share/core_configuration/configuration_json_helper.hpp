#pragma once

#include "json_utility.hpp"
#include "logger.hpp"
#include "types.hpp"
#include <chrono>
#include <functional>
#include <pqrs/gsl.hpp>
#include <pqrs/json.hpp>

namespace krbn::core_configuration::configuration_json_helper {

class base_t {
public:
  virtual ~base_t() = default;
  [[nodiscard]] virtual const std::string& get_key() const = 0;
  virtual void update_value(const nlohmann::json& json,
                            error_handling error_handling) = 0;
  virtual void update_json(nlohmann::json& json) const = 0;
};

template <typename T>
class value_t final : public base_t {
public:
  value_t(const std::string& key,
          T& value,
          const T& default_value)
      : key_(key),
        value_(value),
        default_value_(default_value) {
    value_ = default_value_;
  }

  [[nodiscard]] const std::string& get_key() const override {
    return key_;
  }

  [[nodiscard]] T& get_value() const {
    return value_;
  }

  [[nodiscard]] const T& get_default_value() const {
    return default_value_;
  }

  void set_default_value(const T& value) {
    const auto uses_default_value = (value_ == default_value_);

    default_value_ = value;

    if (uses_default_value) {
      value_ = default_value_;
    }
  }

  void update_value(const nlohmann::json& json,
                    error_handling error_handling) override {
    pqrs::json::requires_object(json, "json");

    auto it = json.find(key_);
    if (it == std::end(json)) {
      return;
    }

    try {
      if constexpr (std::is_same<T, std::string>::value) {
        value_ = json_utility::unmarshal_string(key_, *it);

      } else if constexpr (std::is_same<T, std::chrono::milliseconds>::value) {
        pqrs::json::requires_number(*it, "`" + key_ + "`");

        value_ = std::chrono::milliseconds(it->template get<int>());

      } else {
        if constexpr (std::is_same<T, bool>::value) {
          pqrs::json::requires_boolean(*it, "`" + key_ + "`");
        } else if constexpr (std::is_same<T, int>::value ||
                             std::is_same<T, double>::value) {
          pqrs::json::requires_number(*it, "`" + key_ + "`");
        }

        value_ = it->template get<T>();
      }

    } catch (std::exception& e) {
      if (error_handling == error_handling::strict) {
        throw;
      } else {
        logger::get_logger()->warn(e.what());
      }
    }
  }

  void update_json(nlohmann::json& json) const override {
    if (value_ != default_value_) {
      if constexpr (std::is_same<T, std::string>::value) {
        json[key_] = json_utility::marshal_string(value_);

      } else if constexpr (std::is_same<T, std::chrono::milliseconds>::value) {
        json[key_] = value_.count();

      } else {
        // For generic values, save them as they are.
        json[key_] = value_;
      }

    } else {
      // Remove it from the JSON if it is the same as the default value.
      json.erase(key_);
    }
  }

private:
  std::string key_;
  T& value_;
  T default_value_;
};

template <typename T>
class object_t final : public base_t {
public:
  object_t(const std::string& key,
           pqrs::not_null_shared_ptr_t<T>& value)
      : key_(key),
        value_(value) {
  }

  [[nodiscard]] const std::string& get_key() const override {
    return key_;
  }

  void update_value(const nlohmann::json& json,
                    error_handling error_handling) override {
    auto it = json.find(key_);
    if (it == std::end(json)) {
      return;
    }

    try {
      value_ = std::make_shared<T>(*it,
                                   error_handling);
    } catch (pqrs::json::unmarshal_error& e) {
      throw pqrs::json::unmarshal_error(fmt::format("`{0}` error: {1}", key_, e.what()));
    }
  }

  void update_json(nlohmann::json& json) const override {
    auto j = value_->to_json();
    if (!j.empty()) {
      json[key_] = j;
    } else {
      json.erase(key_);
    }
  }

private:
  std::string key_;
  pqrs::not_null_shared_ptr_t<T>& value_;
};

template <typename T>
class array_t final : public base_t {
public:
  using value_factory = std::function<pqrs::not_null_shared_ptr_t<T>(const nlohmann::json&, error_handling)>;

  array_t(const std::string& key,
          std::vector<pqrs::not_null_shared_ptr_t<T>>& value)
      : array_t(key,
                value,
                [](const auto& json, auto error_handling) {
                  return std::make_shared<T>(json, error_handling);
                }) {
  }

  array_t(const std::string& key,
          std::vector<pqrs::not_null_shared_ptr_t<T>>& value,
          value_factory factory)
      : key_(key),
        value_(value),
        factory_(std::move(factory)) {
  }

  [[nodiscard]] const std::string& get_key() const override {
    return key_;
  }

  void update_value(const nlohmann::json& json,
                    error_handling error_handling) override {
    pqrs::json::requires_object(json, "json");

    auto it = json.find(key_);
    if (it == std::end(json)) {
      return;
    }

    pqrs::json::requires_array(*it, "`" + key_ + "`");

    for (const auto& j : *it) {
      try {
        value_.push_back(factory_(j, error_handling));
      } catch (const pqrs::json::unmarshal_error& e) {
        throw pqrs::json::unmarshal_error(fmt::format("`{0}` entry error: {1}", key_, e.what()));
      }
    }
  }

  void update_json(nlohmann::json& json) const override {
    auto array = nlohmann::json::array();

    for (const auto& v : value_) {
      auto j = v->to_json();
      if (!j.empty()) {
        array.push_back(j);
      }
    }

    if (!array.empty()) {
      json[key_] = array;
    } else {
      json.erase(key_);
    }
  }

private:
  std::string key_;
  std::vector<pqrs::not_null_shared_ptr_t<T>>& value_;
  value_factory factory_;
};

class helper_values final {
public:
  template <typename T>
  void push_back_value(const std::string& key,
                       T& value,
                       const T& default_value) {
    values_.push_back(std::make_shared<value_t<T>>(key,
                                                   value,
                                                   default_value));
  }

  template <typename T>
  void push_back_object(const std::string& key,
                        pqrs::not_null_shared_ptr_t<T>& value) {
    values_.push_back(std::make_shared<object_t<T>>(key,
                                                    value));
  }

  template <typename T>
  void push_back_array(const std::string& key,
                       std::vector<pqrs::not_null_shared_ptr_t<T>>& value) {
    values_.push_back(std::make_shared<array_t<T>>(key,
                                                   value));
  }

  template <typename T>
  void push_back_array(const std::string& key,
                       std::vector<pqrs::not_null_shared_ptr_t<T>>& value,
                       typename array_t<T>::value_factory factory) {
    values_.push_back(std::make_shared<array_t<T>>(key,
                                                   value,
                                                   std::move(factory)));
  }

  void update_value(const nlohmann::json& json,
                    error_handling error_handling) {
    for (const auto& v : values_) {
      v->update_value(json,
                      error_handling);
    }
  }

  void update_json(nlohmann::json& json) const {
    for (const auto& v : values_) {
      v->update_json(json);
    }
  }

  template <typename T>
  [[nodiscard]] std::shared_ptr<value_t<T>> find_value(const T& value) const {
    for (const auto& v : values_) {
      if (auto p = std::dynamic_pointer_cast<value_t<T>>(pqrs::unwrap_not_null(v))) {
        if (&(p->get_value()) == &value) {
          return p;
        }
      }
    }

    return nullptr;
  }

  template <typename T>
  [[nodiscard]] T find_default_value(const T& value, T fallback_value) const {
    if (auto v = find_value(value)) {
      return v->get_default_value();
    }

    // Unreachable in a normal case
    return fallback_value;
  }

  [[nodiscard]] bool find_default_value(const bool& value) const {
    return find_default_value(value, false);
  }

  [[nodiscard]] double find_default_value(const double& value) const {
    return find_default_value(value, 0.0);
  }

  [[nodiscard]] int find_default_value(const int& value) const {
    return find_default_value(value, 0);
  }

  [[nodiscard]] std::chrono::milliseconds find_default_value(const std::chrono::milliseconds& value) const {
    return find_default_value(value, std::chrono::milliseconds(0));
  }

  [[nodiscard]] std::string find_default_value(const std::string& value) const {
    return find_default_value(value, std::string(""));
  }

  template <typename T>
  void set_default_value(const T& value, const T& default_value) const {
    if (auto v = find_value(value)) {
      v->set_default_value(default_value);
    }
  }

private:
  std::vector<pqrs::not_null_shared_ptr_t<base_t>> values_;
};

} // namespace krbn::core_configuration::configuration_json_helper
