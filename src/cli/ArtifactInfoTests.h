#ifndef WORLDWALKER_CLI_ARTIFACTINFOTESTS_H
#define WORLDWALKER_CLI_ARTIFACTINFOTESTS_H

// `wwcli artifactinfo [<artifact.wwa>]`: what an opened artifact says about
// itself over the C ABI — ww_artifact_format_version and
// ww_artifact_collision_fingerprint. Returns 0 when every check holds, 1 on any
// failure.
//
// Needs no artifact and no cache. It writes small artifacts of its own (header,
// directory, provenance section) to a temporary directory and opens each one
// through ww_artifact_open. Four layers:
//   * memory:      a large record costs no more than a few times its own size;
//   * fingerprint: readable records return the stated value, 0 included; every
//     unreadable record still opens, then answers WW_ERR_NOT_FOUND with the
//     output zeroed and a reason in ww_last_error;
//   * arguments:   NULL handles and NULL outputs;
//   * open:        malformed headers, directories and provenance lengths are
//     refused with a reason rather than read out of bounds.
//
// With an artifact, also prints that file's version and fingerprint, and fails
// when the fingerprint is not available.
int runArtifactInfoTests(const char *artifactPath);

#endif  // WORLDWALKER_CLI_ARTIFACTINFOTESTS_H
