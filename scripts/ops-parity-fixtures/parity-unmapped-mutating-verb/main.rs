enum Action {
    Help,
    Reboot,
}

const VERBS: &[VerbSpec] = &[
    VerbSpec {
        name: "help",
        action_arm: "Action::Help",
        mutates: false,
    },
    VerbSpec {
        name: "reboot",
        action_arm: "Action::Reboot",
        mutates: true,
    },
];
