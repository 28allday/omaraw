pragma ComponentBehavior: Bound
import QtQuick
import OmaRaw.Ui

// Related short adjustments share one fold. Their effects and actions stay
// independent: resetting exposure must never reset contrast or shadows.
ToolCard {
    id: root
    required property var operations
    // A shared effect can contribute just one field here. Its whole-effect
    // actions stay with its main editor; a row still has its own value reset.
    property var fields: ({})
    property var sharedTips: ({})
    readonly property var rows: (engine.paramsVersion, operations.reduce((all, op) => all.concat(Names.ordered(engine.paramsFor(op).filter(p => !fields[op] || fields[op].includes(p.field)))), []))
    available: rows.length > 0
    // An adjustment that also holds another tool's settings in use is left
    // to its own switch: hiding Light must not take the saturation away.
    readonly property var switchable: (engine.paramsVersion, operations.filter(op => !fields[op] || !controller.paramsChanged(engine.paramsFor(op).filter(p => !fields[op].includes(p.field)))))
    readonly property var switchedOn: (engine.paramsVersion, switchable.filter(op => engine.moduleEnabled(op)))
    // A hidden effect may read as zero (`idle`) although its setting is kept.
    readonly property var worthShowing: switchable.filter(op => { const own = rows.filter(p => p.op === op); return controller.paramsChanged(own) || own.some(p => p.idle !== undefined && p.configured && !p.enabled) })
    moduleOn: switchedOn.length > 0
    toggleEnabled: () => controller.switchTogether(key, switchable, switchedOn, worthShowing)
    changed: controller.paramsChanged(rows)
    contributes: controller.paramsChanged(rows.filter(p => p.enabled))
    ModuleRows {
        width: parent.width
        rows: root.rows
        inlineActions: true
        actionOperations: root.operations.filter(op => !root.fields[op])
        sharedTips: root.sharedTips
        saveEnabled: root.controller.develop !== null
        onSavePresetRequested: (operation, label) => root.controller.saveModulePreset(operation, label)
    }
}
