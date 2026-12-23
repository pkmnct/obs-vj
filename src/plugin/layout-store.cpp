#include "plugin/layout-store.hpp"

#include <cstring>

namespace pm {

namespace {

constexpr int kFormatVersion = 1;

obs_data_array_t *quadToArray(const Quad &q)
{
	obs_data_array_t *array = obs_data_array_create();
	for (const Vec2 &p : q) {
		obs_data_t *point = obs_data_create();
		obs_data_set_double(point, "x", p.x);
		obs_data_set_double(point, "y", p.y);
		obs_data_array_push_back(array, point);
		obs_data_release(point);
	}
	return array;
}

Quad quadFromArray(obs_data_array_t *array, const Quad &fallback)
{
	if (!array || obs_data_array_count(array) != 4) {
		return fallback;
	}
	Quad q;
	for (size_t i = 0; i < 4; ++i) {
		obs_data_t *point = obs_data_array_item(array, i);
		q[i] = {obs_data_get_double(point, "x"), obs_data_get_double(point, "y")};
		obs_data_release(point);
	}
	return q;
}

const char *kindName(OutputKind kind)
{
	return kind == OutputKind::Preview ? "preview" : "projection";
}

OutputKind kindFromName(const char *name)
{
	return name && strcmp(name, "preview") == 0 ? OutputKind::Preview : OutputKind::Projection;
}

} // namespace

obs_data_t *layoutToData(const Layout &layout)
{
	obs_data_t *data = obs_data_create();
	obs_data_set_int(data, "version", kFormatVersion);

	obs_data_array_t *outputs = obs_data_array_create();
	for (const Output &o : layout.outputs) {
		obs_data_t *od = obs_data_create();
		obs_data_set_string(od, "id", o.id.c_str());
		obs_data_set_string(od, "name", o.name.c_str());
		obs_data_set_string(od, "kind", kindName(o.kind));
		obs_data_set_bool(od, "enabled", o.enabled);
		obs_data_set_string(od, "monitor_device_path", o.monitor.devicePath.c_str());
		obs_data_set_string(od, "monitor_label", o.monitor.label.c_str());

		obs_data_array_t *slices = obs_data_array_create();
		for (const Slice &s : o.slices) {
			obs_data_t *sd = obs_data_create();
			obs_data_set_string(sd, "name", s.name.c_str());
			obs_data_set_bool(sd, "enabled", s.enabled);
			obs_data_array_t *input = quadToArray(s.input);
			obs_data_array_t *output = quadToArray(s.output);
			obs_data_set_array(sd, "input", input);
			obs_data_set_array(sd, "output", output);
			obs_data_array_release(input);
			obs_data_array_release(output);
			obs_data_array_push_back(slices, sd);
			obs_data_release(sd);
		}
		obs_data_set_array(od, "slices", slices);
		obs_data_array_release(slices);

		obs_data_array_push_back(outputs, od);
		obs_data_release(od);
	}
	obs_data_set_array(data, "outputs", outputs);
	obs_data_array_release(outputs);
	return data;
}

Layout layoutFromData(obs_data_t *data)
{
	Layout layout;
	if (!data) {
		return layout;
	}

	const long long version = obs_data_get_int(data, "version");
	if (version > kFormatVersion) {
		blog(LOG_WARNING,
		     "[obs-vj] layout was saved by a newer version (format %lld, this build reads %d); "
		     "unknown settings will be dropped on save",
		     version, kFormatVersion);
	}

	obs_data_array_t *outputs = obs_data_get_array(data, "outputs");
	size_t outputCount = obs_data_array_count(outputs);
	for (size_t i = 0; i < outputCount; ++i) {
		obs_data_t *od = obs_data_array_item(outputs, i);
		// Older or hand-edited files may omit keys; missing must not mean off.
		obs_data_set_default_bool(od, "enabled", true);
		Output o;
		o.id = obs_data_get_string(od, "id");
		o.name = obs_data_get_string(od, "name");
		o.kind = kindFromName(obs_data_get_string(od, "kind"));
		o.enabled = obs_data_get_bool(od, "enabled");
		o.monitor.devicePath = obs_data_get_string(od, "monitor_device_path");
		o.monitor.label = obs_data_get_string(od, "monitor_label");

		obs_data_array_t *slices = obs_data_get_array(od, "slices");
		size_t sliceCount = obs_data_array_count(slices);
		for (size_t j = 0; j < sliceCount; ++j) {
			obs_data_t *sd = obs_data_array_item(slices, j);
			obs_data_set_default_bool(sd, "enabled", true);
			Slice s;
			s.name = obs_data_get_string(sd, "name");
			s.enabled = obs_data_get_bool(sd, "enabled");
			obs_data_array_t *input = obs_data_get_array(sd, "input");
			obs_data_array_t *output = obs_data_get_array(sd, "output");
			s.input = quadFromArray(input, s.input);
			s.output = quadFromArray(output, s.output);
			obs_data_array_release(input);
			obs_data_array_release(output);
			o.slices.push_back(s);
			obs_data_release(sd);
		}
		obs_data_array_release(slices);

		// Output windows are keyed by id, so ids must be unique.
		if (o.id.empty() || layout.find(o.id)) {
			o.id = layout.uniqueId(o.kind == OutputKind::Preview ? "preview" : "output");
		}
		layout.outputs.push_back(std::move(o));
		obs_data_release(od);
	}
	obs_data_array_release(outputs);
	return layout;
}

} // namespace pm
