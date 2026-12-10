enum Action {
    Help,
    Reboot,
}

const VERBS: &[VerbSpec] = &[VerbSpec {
    name: "help",
    action_arm: "Action::Help",
    mutates: false,
}];
