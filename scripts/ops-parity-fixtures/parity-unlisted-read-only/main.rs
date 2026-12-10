enum Action {
    Help,
    Inspect,
}

const VERBS: &[VerbSpec] = &[
    VerbSpec {
        name: "help",
        action_arm: "Action::Help",
        mutates: false,
    },
    VerbSpec {
        name: "inspect",
        action_arm: "Action::Inspect",
        mutates: false,
    },
];
