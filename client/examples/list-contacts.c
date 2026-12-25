/* SPDX-License-Identifier: MIT */
/*
 * list-contacts.c -- the smallest useful Syncd client: print every contact
 * the canonical store holds for a device, as vCards.
 *
 *   cc list-contacts.c -lsyncd-client -o list-contacts && ./list-contacts nada
 */
#include <syncd_client.h>

#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv)
{
	if (argc != 2) {
		fprintf(stderr, "usage: %s DEVICE\n", argv[0]);
		return 2;
	}
	syncd_client_t *c;
	char err[300];
	if (syncd_client_connect(&c, NULL, "list-contacts-example", err, sizeof(err)) != 0) {
		fprintf(stderr, "%s\n", err);
		return 1;
	}
	uint64_t cursor = 0;
	bool more = true;
	while (more) {
		syncd_item_t *items;
		size_t n;
		if (syncd_client_changes(c, argv[1], "contacts", cursor, &items, &n, &cursor, &more) != 0) {
			fprintf(stderr, "%s\n", syncd_client_last_error(c)->message);
			return 1;
		}
		for (size_t i = 0; i < n; i++) {
			syncd_item_t full;
			if (items[i].deleted || syncd_client_get(c, items[i].uid, &full) != 0)
				continue;
			if (full.text)
				fputs(full.text, stdout);
			syncd_item_release(&full);
		}
		free(items);
	}
	/* keep `cursor` somewhere and pass it next time to get only what changed */
	syncd_client_close(c);
	return 0;
}
