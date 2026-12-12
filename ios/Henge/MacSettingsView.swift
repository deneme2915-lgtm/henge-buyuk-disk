import SwiftUI

/// One Mac: what it has, and what can be done with it.
struct MacSettingsView: View {
    @ObservedObject private var machines = Machines.shared
    @Environment(\.dismiss) private var dismiss
    @State private var mac: VirtualMac
    @State private var confirmDelete = false
    @State private var confirmExpandGB: Int?
    @State private var storageError: String?
    @State private var movingExport = false
    @AppStorage("henge.cpus") private var cpus = 4

    init(mac: VirtualMac) { _mac = State(initialValue: mac) }

    private var expandChoices: [Int] {
        Device.storageChoices.filter { (Int64($0) << 30) > mac.diskBytes }
    }

    var body: some View {
        ScrollView {
            VStack(spacing: 0) {
                DeskHeading("Name")
                TextField("Name", text: $mac.name)
                    .font(.system(size: 16))
                    .submitLabel(.done)
                    .padding(.horizontal, 17)
                    .padding(.vertical, 14)
                    .deskCard()
                    .onSubmit(save)

                DeskHeading("Memory")
                VStack(alignment: .leading, spacing: 12) {
                    HStack(alignment: .firstTextBaseline) {
                        Text("\(mac.ramMB / 1024) GB").font(.system(size: 26, weight: .bold))
                        Spacer()
                        Text(Entitlements.increasedMemory ? "Outside the app's limit once JIT is on" : "Used from free storage if needed")
                            .font(.system(size: 13)).foregroundStyle(Desk.dim).multilineTextAlignment(.trailing)
                    }
                    Stepper("Memory", value: Binding(get: { mac.ramMB / 1024 }, set: { mac.ramMB = $0 * 1024; save() }), in: Device.memoryChoices)
                        .font(.system(size: 16))
                    if let note = Device.memoryNote(mac.ramMB / 1024) {
                        Text(note).font(.system(size: 13)).foregroundStyle(Desk.dim)
                    }
                }
                .padding(17)
                .deskCard()

                DeskHeading("Processors")
                Stepper(value: $cpus, in: 1...6) {
                    HStack {
                        Text("CPUs").font(.system(size: 16))
                        Spacer()
                        Text("\(cpus)").font(.system(size: 16, weight: .semibold))
                    }
                }
                .padding(.horizontal, 17)
                .padding(.vertical, 10)
                .deskCard()

                DeskHeading("About This Mac")
                VStack(alignment: .leading, spacing: 12) {
                    Toggle(isOn: Binding(get: { mac.reportHostIdentity ?? false }, set: {
                        mac.reportHostIdentity = $0
                        if !$0 { mac.reportHostModelID = false }
                        save()
                    })) {
                        Text("Report this \(Device.name)").font(.system(size: 16))
                    }
                    Text("The Mac says it is \(Device.marketingName)\(Device.chipName.map { " with the \($0) chip" } ?? ""). Changes apply the next time this Mac starts.")
                        .font(.system(size: 13)).foregroundStyle(Desk.dim)
                    if mac.reportHostIdentity == true {
                        Toggle(isOn: Binding(get: { mac.reportHostModelID ?? false }, set: { mac.reportHostModelID = $0; save() })) {
                            Text("Also report a model identifier").font(.system(size: 16))
                        }
                        Text("Reports \(Device.snappedModelIdentifier(forOS: mac.osName)) so this Mac shows a matching icon; the name stays \(Device.marketingName). Snaps to the newest \(Device.name) this macOS recognises. Experimental: macOS keys some hardware decisions off the model.")
                            .font(.system(size: 13)).foregroundStyle(Desk.dim)
                    }
                }
                .padding(17)
                .deskCard()

                DeskHeading("Screen")
                VStack(alignment: .leading, spacing: 12) {
                    Picker("Screen", selection: Binding(get: {
                        if mac.isRetina { return "retina" }
                        if mac.screen.width == Device.ecoScreen.width,
                           mac.screen.height == Device.ecoScreen.height { return "eco" }
                        if mac.screen.width == Device.performanceScreen.width,
                           mac.screen.height == Device.performanceScreen.height { return "performance" }
                        if mac.screen.width == Device.qhdScreen.width,
                           mac.screen.height == Device.qhdScreen.height { return "qhd" }
                        if mac.screen.width == Device.wideScreen.width,
                           mac.screen.height == Device.wideScreen.height { return "wide" }
                        return "fit"
                    }, set: { choice in
                        mac.retina = choice == "retina"
                        switch choice {
                        case "retina": break
                        case "eco": (mac.screenWidth, mac.screenHeight) = Device.ecoScreen
                        case "performance": (mac.screenWidth, mac.screenHeight) = Device.performanceScreen
                        case "wide": (mac.screenWidth, mac.screenHeight) = Device.wideScreen
                        case "qhd": (mac.screenWidth, mac.screenHeight) = Device.qhdScreen
                        default: (mac.screenWidth, mac.screenHeight) = Device.fittingScreen
                        }
                        save()
                    })) {
                        if Device.isPad {
                            Text("Eco").tag("eco")
                            Text("Perf").tag("performance")
                            Text("Fit").tag("fit")
                            Text("Retina").tag("retina")
                            Text("16:9").tag("wide")
                            Text("QHD").tag("qhd")
                        } else {
                            if Device.fittingScreen.height != 1080 {
                                Text("Fit this \(Device.name)").tag("fit")
                            }
                            Text("16:9").tag("wide")
                            Text("16:9 QHD").tag("qhd")
                        }
                    }
                    .pickerStyle(.segmented)
                    Text("\(mac.screen.width) × \(mac.screen.height)\(mac.screen.width == Device.qhdScreen.width && mac.screen.height == Device.qhdScreen.height ? " (16:9 QHD)" : ""). \(Device.isPad ? "Eco renders ~56% fewer pixels than Fit (coolest); Perf renders ~30% fewer. " : "")Changes apply the next time this Mac starts.")
                        .font(.system(size: 13)).foregroundStyle(Desk.dim)
                }
                .padding(17)
                .deskCard()

                DeskHeading("Storage")
                VStack(alignment: .leading, spacing: 11) {
                    HStack {
                        Text("\(ByteText.string(UInt64(max(mac.bytesUsed, 0)))) used").font(.system(size: 16))
                        Spacer()
                        Text("of \(ByteText.string(UInt64(max(mac.diskBytes, 0))))").font(.system(size: 16)).foregroundStyle(Desk.dim)
                    }
                    DeskBar(fraction: Double(mac.bytesUsed) / Double(max(mac.diskBytes, 1)))
                    if !expandChoices.isEmpty {
                        divider
                        Menu {
                            ForEach(expandChoices, id: \.self) { gb in
                                Button(Device.storageLabel(gb)) { confirmExpandGB = gb }
                            }
                        } label: {
                            HStack {
                                Text("Expand Storage").font(.system(size: 16)).foregroundStyle(Desk.accentLight)
                                Spacer()
                                Image(systemName: "chevron.up.chevron.down")
                                    .font(.system(size: 13, weight: .semibold))
                                    .foregroundStyle(Desk.accentLight)
                            }
                            .padding(.vertical, 2)
                            .contentShape(Rectangle())
                        }
                        .disabled(machines.exporting != nil || machines.importing != nil)
                        Text("Storage can be expanded, not shrunk. After expanding, run \"diskutil repairDisk disk0\" and \"diskutil apfs resizeContainer disk0s2 0\" in macOS Terminal so macOS uses the extra space.")
                            .font(.system(size: 13)).foregroundStyle(Desk.dim)
                    }
                    if let storageError {
                        Text(storageError).font(.system(size: 13)).foregroundStyle(Desk.bad)
                    }
                }
                .padding(17)
                .deskCard()

                DeskHeading("Manage")
                manage
            }
            .padding(.horizontal, 16)
            .padding(.bottom, 24)
            .deskColumn()
        }
        .background(Desk.page)
        .navigationTitle(mac.name)
        .navigationBarTitleDisplayMode(.inline)
        .onDisappear(perform: save)
        .fileMover(isPresented: $movingExport, file: machines.lastExport) { result in
            switch result {
            case .success: machines.lastExport = nil
            case .failure(let error): machines.lastError = error.localizedDescription
            }
        }
        .confirmationDialog("Delete \(mac.name)?", isPresented: $confirmDelete, titleVisibility: .visible) {
            Button("Delete", role: .destructive) {
                machines.delete(mac.id)
                dismiss()
            }
        } message: {
            Text("Its disk is removed from this \(Device.name).")
        }
        .confirmationDialog(
            confirmExpandGB.map { "Expand \(mac.name)'s storage to \(Device.storageLabel($0))?" } ?? "Expand storage?",
            isPresented: Binding(get: { confirmExpandGB != nil }, set: { if !$0 { confirmExpandGB = nil } }),
            titleVisibility: .visible
        ) {
            if let gb = confirmExpandGB {
                Button("Expand to \(Device.storageLabel(gb))") {
                    do {
                        mac = try machines.expandDisk(mac, to: Int64(gb) << 30)
                        storageError = nil
                    } catch {
                        storageError = error.localizedDescription
                    }
                    confirmExpandGB = nil
                }
            }
        } message: {
            Text("This grows the sparse virtual disk and clears any saved Instant Resume state. Shrinking later is not possible.")
        }
    }

    private var manage: some View {
        VStack(spacing: 0) {
            if let name = machines.exporting {
                VStack(alignment: .leading, spacing: 9) {
                    Text("Exporting \(name)… keep Henge open").font(.system(size: 15))
                    DeskBar(fraction: machines.exported)
                }
                .padding(17)
            } else {
                row("Export", symbol: "square.and.arrow.up", tint: Desk.accentLight) { machines.export(mac) }
            }
            if let folder = machines.lastExport {
                divider
                VStack(alignment: .leading, spacing: 8) {
                    Text("Saved in Files, under Henge, Exports, \(folder.lastPathComponent). Deleting Henge deletes it too, so move it somewhere else first.")
                        .font(.system(size: 13)).foregroundStyle(Desk.dim)
                    Button("Move Out of Henge…") { movingExport = true }
                        .font(.system(size: 15, weight: .semibold)).foregroundStyle(Desk.accentLight)
                }
                .padding(17)
                .frame(maxWidth: .infinity, alignment: .leading)
            }
            divider
            row("Delete this Mac", symbol: nil, tint: Desk.bad) { confirmDelete = true }
        }
        .deskCard()
    }

    private var divider: some View { Rectangle().fill(Desk.hairline).frame(height: 0.5) }

    private func row(_ title: String, symbol: String?, tint: Color, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            HStack {
                Text(title).font(.system(size: 16)).foregroundStyle(tint)
                Spacer()
                if let symbol { Image(systemName: symbol).foregroundStyle(tint) }
            }
            .padding(.horizontal, 17)
            .padding(.vertical, 14)
            .contentShape(Rectangle())
        }
    }

    private func save() {
        if mac.name.isEmpty { mac.name = "Mac" }
        machines.update(mac)
    }
}
