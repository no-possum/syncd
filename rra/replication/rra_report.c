/* SPDX-License-Identifier: MIT */
#include "rra_report.h"

#include <inttypes.h>
#include <string.h>

bool rra_report_all_ok(const rra_transaction_report_t *report)
{
	if (report->status != RRA_OK || report->stage != RRA_TX_DONE)
		return false;
	for (size_t i = 0; i < report->read.stream_count; i++)
		if (report->read.streams[i].result != RRA_STREAM_OK)
			return false;
	return true;
}

void rra_report_print(FILE *out, const rra_transaction_report_t *r, bool list_objects)
{
	const rra_read_report_t *rd = &r->read;

	fprintf(out, "RRA read-only transaction: %s\n", r->status == RRA_OK ? "completed" : "FAILED");
	if (r->status != RRA_OK) {
		fprintf(out, "  stopped while: %s", rra_tx_stage_str(r->stage));
		if (r->stage == RRA_TX_READ)
			fprintf(out, " / %s", rra_read_stage_str(rd->stage));
		fprintf(out, "\n  reason: %s\n", rd->error[0] ? rd->error : rra_status_str(r->status));
		if (r->stage == RRA_TX_LISTEN && r->bind_errno)
			fprintf(out, "  bind errno: %d (%s)\n", r->bind_errno, strerror(r->bind_errno));
	}

	fprintf(out, "\nConnection\n");
	fprintf(out, "  command channel accepted: %s", r->accept.command_accepted ? "yes" : "no");
	if (r->accept.command_accepted)
		fprintf(out, " (from %s:%u)", r->accept.peer_ip, r->accept.command_peer_port);
	fprintf(out, "\n  data channel accepted:    %s", r->accept.data_accepted ? "yes" : "no");
	if (r->accept.data_accepted)
		fprintf(out, " (from %s:%u)", r->accept.peer_ip, r->accept.data_peer_port);
	fprintf(out, "\n  time to both connections: %d ms\n", r->accept.elapsed_ms);
	if (r->accept.rejected_peers)
		fprintf(out, "  REJECTED %u connection(s) from other addresses (last: %s)\n", r->accept.rejected_peers,
			r->accept.last_rejected_ip);

	if (rd->types.count || rd->stage > RRA_STAGE_DISCOVER) {
		fprintf(out, "\nDatastore types reported by the device (%zu)\n", rd->types.count);
		fprintf(out, "  %-10s %-7s %-10s %-18s %-10s %s\n", "type id", "count", "bytes", "filetime", "word0", "name1 / name2");
		for (size_t i = 0; i < rd->types.count; i++) {
			const rra_type_t *t = &rd->types.types[i];
			fprintf(out, "  0x%08x %-7u %-10u 0x%016" PRIx64 " 0x%08x %s / %s\n", t->id, t->count, t->total_size, t->filetime,
				t->offset_00, t->name1, t->name2);
		}
		fprintf(out, "  reply header words (meaning unknown):");
		for (int i = 0; i < 7; i++)
			fprintf(out, " %08x", rd->types.header_unknown[i]);
		fprintf(out, "\n");
		if (rd->types.trailing_bytes)
			fprintf(out, "  NOTE: %zu unexplained byte(s) after the last type record\n", rd->types.trailing_bytes);
	}

	if (rd->stage > RRA_STAGE_SUBSCRIBE) {
		fprintf(out, "\nSubscription\n");
		fprintf(out, "  types ignored: %u, reply payload: %u bytes (librra expects 16), words: %08x %08x %08x\n",
			rd->subscribe.ignored_count, rd->subscribe.reply_size, rd->subscribe.reply_words[0],
			rd->subscribe.reply_words[1], rd->subscribe.reply_words[2]);
	}

	if (rd->stage > RRA_STAGE_SUBSCRIBE) {
		const rra_inventory_t *inv = &rd->inventory;
		fprintf(out, "\nNotifications\n");
		if (inv->have_partners)
			fprintf(out, "  partners: current=%u ids=%08x %08x unknown=%08x %08x %08x\n", inv->partners.current,
				inv->partners.ids[0], inv->partners.ids[1], inv->partners.unknown[0], inv->partners.unknown[1],
				inv->partners.unknown[2]);
		else
			fprintf(out, "  partners: no 0x69/0x02000000 notification received\n");
		for (size_t i = 0; i < inv->type_count; i++) {
			const rra_type_inventory_t *t = &inv->types[i];
			fprintf(out, "  type 0x%08x: %zu id(s); messages: %u x 0x04000000, %u x 0x06000000, %u x update\n", t->type_id,
				t->count, t->ids4_messages, t->ids6_messages, t->update_messages);
		}
		if (rd->notify_window_hit_max)
			fprintf(out, "  NOTE: events were still arriving when the collection window closed\n");
		if (inv->negotiation_messages)
			fprintf(out, "  device sent %u negotiation request(s) (0x65), NOT answered; last: type=%08x old=%08x new=%08x flags=%08x\n",
				inv->negotiation_messages, inv->last_negotiation.type_id, inv->last_negotiation.old_id,
				inv->last_negotiation.new_id, inv->last_negotiation.flags);
		if (inv->error_messages)
			fprintf(out, "  device sent %u error packet(s) (0x6E); last: type=%08x object=%08x hr=%08x\n", inv->error_messages,
				inv->last_error.type_id, inv->last_error.object_id, inv->last_error.hresult);
		if (inv->unknown_notify_codes)
			fprintf(out, "  %u notification(s) with an unknown code (last 0x%08x)\n", inv->unknown_notify_codes,
				inv->last_unknown_notify_code);
		if (inv->unknown_commands)
			fprintf(out, "  %u unrecognised command(s) (last 0x%04x)\n", inv->unknown_commands, inv->last_unknown_command);
	}

	for (size_t i = 0; i < rd->stream_count; i++) {
		const rra_stream_report_t *s = &rd->streams[i];
		fprintf(out, "\nStream \"%s\": %s\n", s->datastore, rra_stream_result_str(s->result));
		if (!s->type_found)
			continue;
		fprintf(out, "  runtime type id 0x%08x, advertised: %u object(s), %u byte(s)\n", s->type.id, s->type.count,
			s->type.total_size);
		if (!s->inventory_received) {
			fprintf(out, "  inventory: NONE RECEIVED. This is not evidence that the datastore is empty.\n");
			continue;
		}
		fprintf(out, "  inventory as reported by the device: %zu unchanged, %zu changed, %zu deleted\n", s->unchanged,
			s->changed, s->deleted);
		fprintf(out, "  reported ids %s the advertised object count (%zu vs %u)%s\n",
			s->inventory_matches_advertised_count ? "MATCH" : "DO NOT MATCH", s->unchanged + s->changed, s->type.count,
			s->inventory_matches_advertised_count ? "" : ": inventory completeness is NOT established");
		fprintf(out, "  objects: %zu requested, %zu retrieved, %zu persisted, %zu not persisted, %zu device errors, %zu missing\n",
			s->requested, s->retrieved, s->persisted, s->sink_failed, s->device_errors, s->missing);
		fprintf(out, "  payload bytes: %" PRIu64 "; STOP markers: %u", s->payload_bytes, s->stop_markers);
		if (s->stop_markers)
			fprintf(out, " (last STOP header type=%08x flags=%08x)", s->last_stop.type_id, s->last_stop.flags);
		fprintf(out, "\n");
		if (s->retrieved)
			fprintf(out, "  chunks: %u total, %u over 0x1000, %u pad-bit mismatches, %u non-zero pad bytes; last object's chunk flags first=%04x last=%04x\n",
				s->chunk_totals.chunks, s->chunk_totals.oversize_chunks, s->chunk_totals.pad_flag_mismatches,
				s->chunk_totals.nonzero_pad_bytes, s->chunk_totals.first_stuff, s->chunk_totals.last_stuff);
		if (list_objects)
			for (size_t k = 0; k < s->object_count; k++) {
				const rra_object_report_t *o = &s->objects[k];
				fprintf(out, "    0x%08x %-9s %-26s", o->object_id, rra_id_state_str(o->state), rra_object_result_str(o->result));
				if (o->result == RRA_OBJ_PERSISTED || o->result == RRA_OBJ_RECEIVED || o->result == RRA_OBJ_SINK_FAILED)
					fprintf(out, " %u bytes, flags 0x%08x", o->length, o->flags);
				if (o->result == RRA_OBJ_DEVICE_ERROR)
					fprintf(out, " hr 0x%08x", o->device_hresult);
				fprintf(out, "\n");
			}
	}

	fprintf(out, "\nWire totals\n");
	fprintf(out, "  command channel: %" PRIu64 " message(s) / %" PRIu64 " bytes sent, %" PRIu64 " message(s) / %" PRIu64 " bytes received\n",
		rd->counters.cmd_messages_sent, rd->counters.cmd_bytes_sent, rd->counters.cmd_messages_received,
		rd->counters.cmd_bytes_received);
	fprintf(out, "  data channel: %" PRIu64 " bytes received, %" PRIu64 " bytes sent (must be 0)\n",
		rd->counters.data_bytes_received, rd->counters.data_bytes_sent);
	fprintf(out, "  messages refused by the read-only gate: %" PRIu64 " (must be 0)\n", rd->counters.refused_by_gate);
}
