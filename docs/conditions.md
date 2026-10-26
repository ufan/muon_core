# Conditions boundary and reproducibility

Design direction from the platform system architecture §6. No loader or payload conversion is implemented yet. The legacy parameter files (`legacy/config`, read-only) will be split into model, assembly, deployment and app-config tiers at the start of the preprocess iteration, into a new conditions payload repository.

The legacy `config` parameter files contain two distinct scientific inputs: electronic-to-detector channel mapping for decoding, and detector topology/geometry used for preprocessing and track fitting. Preserve original payloads and units until their formats and validation are specified. Alignment is a versioned conditions input, not an algorithm constant.

Future core conditions code owns typed schemas, format adapters, validation and selection. Keep mapping, topology, geometry, alignment and calibration separately identifiable, then resolve a compatible immutable snapshot per run or interval of validity. Validate uniqueness, channel coverage, topology references, coordinate frames, units and payload compatibility before processing. Algorithms receive explicit read-only snapshots; they do not search the filesystem or fetch mutable config branches.

Online acquisition records the selected snapshot identity and raw provenance. Offline processing defaults to recorded conditions and may explicitly select revised conditions for reprocessing; both original and override identities must be retained. Record payload hashes/versions, validity, hardware and firmware identity, software revision, algorithms and parameters. A config Git SHA alone is insufficient when files are untracked or modified. Snapshot exact payload bytes or archive them by content hash. Missing conditions must produce a clear failure, never an implicit current/default substitution.

The future acceptance gate is the same replay event and snapshot producing equivalent preprocessing/reconstruction through online and offline runners, with documented numeric tolerances. 
