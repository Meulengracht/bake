#include <stdio.h>
#include <string.h>
#include <vlog.h>

int main(void)
{
    for (int i = 0; i < 128; i++) {
        FILE* stream = tmpfile();
        char  line[32];
        if (stream == NULL) {
            perror("tmpfile");
            return 1;
        }

        vlog_initialize(VLOG_LEVEL_DISABLED);
        if (vlog_sink_add_text(stream, 0) != 0) {
            fprintf(stderr, "failed to add test sink\n");
            vlog_cleanup();
            fclose(stream);
            return 1;
        }
        vlog_set_output_options(stream, VLOG_OUTPUT_OPTION_NODECO);
        vlog_set_output_level(stream, VLOG_LEVEL_TRACE);
        VLOG_TRACE("test", "last message\n");
        if (i % 2 == 0) {
            vlog_barrier();
        }
        vlog_cleanup();

        rewind(stream);
        if (fgets(line, sizeof(line), stream) == NULL || strcmp(line, "last message\n") != 0) {
            fprintf(stderr, "renderer did not drain before shutdown (iteration %d)\n", i);
            fclose(stream);
            return 1;
        }
        fclose(stream);
    }
    return 0;
}
