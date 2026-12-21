/*
 * Copyright 2026 NVIDIA Corporation.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *    http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

// vk-video-packet-dump writes the packet trace of a packet record: what the recorded producer handed
// the decode context, rebuilt from the record's structures. For a record and the trace written while
// it was recorded, the two traces are equal; scripts/parser_trace_suite.py --mode packet checks it.

#include <cstdio>
#include <cstring>
#include <string>

#include "vkvideo_packet/PacketRecord.h"

int main(int argc, char** argv) {
    const char* input = nullptr;
    const char* output = nullptr;
    bool blobs = false;
    for (int i = 1; i < argc; i++) {
        if ((strcmp(argv[i], "-o") == 0) && (i + 1 < argc)) {
            output = argv[++i];
        } else if (strcmp(argv[i], "--blobs") == 0) {
            blobs = true;
        } else if ((argv[i][0] != '-') && (input == nullptr)) {
            input = argv[i];
        } else {
            input = nullptr;
            break;
        }
    }
    if (input == nullptr) {
        fprintf(stderr,
                "Usage: %s <record> [-o <trace>] [--blobs]\n"
                "Writes the packet trace of a packet record (vk-video-adapter-trace --packet-record, or the\n"
                "decoder sample's --packetRecord).\n",
                argv[0]);
        return 2;
    }
    FILE* out = stdout;
    if (output != nullptr) {
        out = fopen(output, "w");
        if (out == nullptr) {
            fprintf(stderr, "Cannot write %s\n", output);
            return 1;
        }
    }
    std::string error;
    const bool ok = vk::video::packet::WriteRecordTrace(input, out, blobs, error);
    if (out != stdout) {
        fclose(out);
    }
    if (!ok) {
        fprintf(stderr, "%s: %s\n", input, error.c_str());
        return 1;
    }
    return 0;
}
