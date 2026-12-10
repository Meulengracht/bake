#include <chef/cache.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    struct recipe recipe = { 0 };
    struct recipe_cache* cache;
    struct recipe_cache_package_change previous = { RECIPE_CACHE_CHANGE_ADDED, "obsolete" };
    struct recipe_cache_package_change* changes = NULL;
    struct list_item_string packages[16];
    char names[16][16];
    int count = 0;
    int status = 1;

    for (int i = 0; i < 16; i++) {
        snprintf(names[i], sizeof(names[i]), "package-%d", i);
        packages[i].value = names[i];
        list_add(&recipe.environment.host.packages, &packages[i].list_header);
    }
    if (recipe_cache_create(&recipe, ".", &cache) != 0 ||
        recipe_cache_commit_package_changes(cache, &previous, 1) != 0 ||
        recipe_cache_calculate_package_changes(cache, &changes, &count) != 0) {
        return 1;
    }
    if (count != 17) {
        fprintf(stderr, "expected 16 additions and one removal, got %d changes\n", count);
        goto cleanup;
    }
    for (int i = 0; i < 16; i++) {
        if (changes[i].type != RECIPE_CACHE_CHANGE_ADDED || strcmp(changes[i].name, names[i]) != 0) {
            fprintf(stderr, "missing addition for %s\n", names[i]);
            goto cleanup;
        }
    }
    if (changes[16].type != RECIPE_CACHE_CHANGE_REMOVED || strcmp(changes[16].name, previous.name) != 0) {
        fprintf(stderr, "missing removal for %s\n", previous.name);
        goto cleanup;
    }
    status = 0;

cleanup:
    recipe_cache_package_changes_destroy(changes, count);
    return status;
}
