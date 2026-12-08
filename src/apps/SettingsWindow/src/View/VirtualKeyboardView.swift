import SwiftUI

struct VirtualKeyboardView: View {
  @AppLocalizationContext private var localized
  @ObservedObject private var settings = Settings.shared

  private var defaults: SettingsConfiguration.Defaults {
    settings.configuration.defaultConfiguration
  }

  var body: some View {
    ScrollView {
      VStack(alignment: .leading, spacing: 24.0) {
        GroupBox(label: AppLocalizedText("settings.virtual_keyboard.keyboard_type_v2")) {
          VStack(alignment: .leading, spacing: 6.0) {
            KeyboardTypeSelectorView()
          }
          .padding()
          .frame(maxWidth: .infinity, alignment: .leading)
        }

        GroupBox {
          Toggle(
            isOn: $settings.configuration.selectedProfile.virtualHidKeyboard.disableCapsLockDelay
          ) {
            AppLocalizedText([
              "settings.virtual_keyboard.disable_caps_lock_delay",
              " ",
              .init(
                "settings.general.defaults.value",
                arguments: [
                  "value": localized(
                    defaults.selectedProfile.virtualHidKeyboard.disableCapsLockDelay
                      ? "shared.value.on" : "shared.value.off")
                ]),
            ])
          }
          .switchToggleStyle()
          .padding()
          .frame(maxWidth: .infinity, alignment: .leading)
        }

        GroupBox(label: AppLocalizedText("settings.virtual_keyboard.mouse_key")) {
          VStack(alignment: .leading, spacing: 12.0) {
            HStack {
              AppLocalizedText("settings.virtual_keyboard.mouse_key_xy_scale")

              IntTextField(
                value: $settings.configuration.selectedProfile.virtualHidKeyboard.mouseKeyXyScale,
                range: 0...100_000,
                step: 10,
                width: 50)

              AppLocalizedText("settings.general.units.percent")
            }
          }
          .padding()
          .frame(maxWidth: .infinity, alignment: .leading)
        }
      }
      .padding()
    }
  }
}
