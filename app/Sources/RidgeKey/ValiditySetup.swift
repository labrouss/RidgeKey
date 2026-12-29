// SPDX-License-Identifier: MIT
import SwiftUI

struct ValiditySetup: View {
    @EnvironmentObject private var model: AppModel
    @State private var product = ""
    @State private var serial = ""
    @State private var password = ""
    @State private var busy = false
    @State private var message = ""

    private func valid(_ value: String) -> Bool {
        let text = value.trimmingCharacters(in: .whitespacesAndNewlines)
        return !text.isEmpty && text.utf8.count <= 255 &&
            text.rangeOfCharacter(from: .controlCharacters) == nil
    }

    var body: some View {
        Section("Synaptics Validity Pairing") {
            switch model.validityState {
            case "configured":
                Label("Pairing identity saved", systemImage: "checkmark.circle")
            case "missing":
                Text("Verify the identity used when this reader was paired. This will not reset the sensor or erase fingerprints.")
                    .font(.callout).foregroundStyle(.secondary)
                TextField("System product name", text: $product)
                    .disableAutocorrection(true)
                SecureField("System serial number", text: $serial)
                DisclosureGroup("Where can I find these values?") {
                    Text("In BIOS System Information, look for Product Name and Serial Number. On ThinkPads, check Machine Type Model and System-unit serial number. Use the exact original values, including spaces. The SKU and board serial are different fields.")
                    Text("If this reader used a custom identity, restore it from your backup. The values on the label may not work.")
                }
                SecureField("Mac login password", text: $password)
                Text("An administrator must confirm this change. The password is checked once. Only a verified identity is saved on this Mac.")
                    .font(.footnote).foregroundStyle(.secondary)
                HStack {
                    Button("Verify and Save") {
                        let request = ["op": "validity-verify", "device-id": model.sensorID,
                                       "product-name": product, "product-serial": serial,
                                       "password": password]
                        busy = true
                        password = ""
                        serial = ""
                        message = "Checking the reader…"
                        Task { @MainActor in
                            let result = await RKClient.call(request)
                            if result.ok {
                                product = ""
                                message = ""
                            } else {
                                message = result.error == "bad-password" ?
                                    "Check your Mac login password." : result.message
                            }
                            await model.refresh()
                            busy = false
                        }
                    }
                    .disabled(!valid(product) || !valid(serial) || password.isEmpty || !model.reachable)
                    if busy { ProgressView().controlSize(.small) }
                }
                if !message.isEmpty { Text(message).foregroundStyle(.secondary) }
            case "incomplete":
                Text("The existing identity needs attention. Restore the original files from a trusted backup. Nothing was overwritten.")
            default:
                Text("Update the RidgeKey service to configure this reader.")
            }
        }
        .disabled(busy)
        .onDisappear { password = ""; serial = "" }
    }
}
