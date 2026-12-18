/* Jetson regression test for encoder reuse after EOS. Run with a timeout:
 * cc -O2 encoder-reuse.c $(pkg-config --cflags --libs gstreamer-app-1.0) -o reuse
 * timeout 20 ./reuse 264 clip.h264   (or 265 for HEVC)
 */
#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <stdio.h>
#include <string.h>

enum { WIDTH = 640, HEIGHT = 360, FRAMES = 30, BURSTS = 10 };

static GstClockTime
timestamp (unsigned i)
{
  return gst_util_uint64_scale_round (i, GST_SECOND, 30)
      + (i / FRAMES) * 60 * GST_SECOND;
}

static gboolean
has_keyframe_headers (const guint8 *data, gsize size, gboolean is_hevc)
{
  gboolean has_sps = FALSE, has_pps = FALSE, has_idr = FALSE;
  for (gsize i = 0; i + 4 < size; ++i) {
    gsize off = 0;
    if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1)
      off = 3;
    else if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 0 && data[i + 3] == 1)
      off = 4;
    if (!off || i + off >= size)
      continue;
    guint8 hdr = data[i + off];
    if (is_hevc) {
      guint8 nt = (hdr >> 1) & 0x3f;
      if (nt == 33) has_sps = TRUE;
      if (nt == 34) has_pps = TRUE;
      if (nt == 19 || nt == 20) has_idr = TRUE;
    } else {
      guint8 nt = hdr & 0x1f;
      if (nt == 7) has_sps = TRUE;
      if (nt == 8) has_pps = TRUE;
      if (nt == 5) has_idr = TRUE;
    }
    i += off;
  }
  return has_sps && has_pps && has_idr;
}

int
main (int argc, char **argv)
{
  gst_init (&argc, &argv);
  if (argc != 3 || (strcmp (argv[1], "264") && strcmp (argv[1], "265")))
    return 2;
  const gboolean is_hevc = strcmp (argv[1], "265") == 0;

  FILE *out = fopen (argv[2], "wb");
  if (!out)
    g_error ("open failed");
  /* Exports advertise 20 fps even when a recorded burst runs faster. */
  gchar *desc = g_strdup_printf (
      "appsrc name=in format=time caps=video/x-raw,format=NV12,width=%d,"
      "height=%d,framerate=20/1 ! nvvidconv ! video/x-raw(memory:NVMM) ! "
      "nvv4l2h%senc copy-timestamp=true insert-sps-pps=true bitrate=3500000 ! "
      "appsink name=out sync=false async=false wait-on-eos=false",
      WIDTH, HEIGHT, argv[1]);
  GError *error = NULL;
  GstElement *pipe = gst_parse_launch (desc, &error);
  g_free (desc);
  if (error || !pipe)
    g_error ("parse: %s", error ? error->message : "no pipeline");
  GstElement *src = gst_bin_get_by_name (GST_BIN (pipe), "in");
  GstElement *sink = gst_bin_get_by_name (GST_BIN (pipe), "out");
  GstBus *bus = gst_element_get_bus (pipe);
  if (gst_element_set_state (pipe, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
    g_error ("could not start pipeline");

  /* Retain the last sample of each burst across the next flush/restart to
   * exercise pool teardown with an outstanding downstream buffer. */
  GstSample *held = NULL;

  for (unsigned burst = 0; burst < BURSTS; ++burst) {
    if (burst && (!gst_element_send_event (pipe, gst_event_new_flush_start ())
            || !gst_element_send_event (pipe, gst_event_new_flush_stop (FALSE))))
      g_error ("flush failed");

    /* Exercise flush-without-EOS before the middle burst. */
    if (burst == BURSTS / 2) {
      for (unsigned j = 0; j < 6; ++j) {
        GstBuffer *b = gst_buffer_new_allocate (NULL, WIDTH * HEIGHT * 3 / 2, NULL);
        gst_buffer_memset (b, 0, 16 + j, WIDTH * HEIGHT);
        gst_buffer_memset (b, WIDTH * HEIGHT, 128, WIDTH * HEIGHT / 2);
        GST_BUFFER_PTS (b) = timestamp (burst * FRAMES) + j * GST_MSECOND;
        if (gst_app_src_push_buffer (GST_APP_SRC (src), b) != GST_FLOW_OK)
          g_error ("pre-flush push failed");
      }
      /* Wait for at least one encoded sample so frames actually reached the
       * encoder before flushing without EOS. */
      GstSample *discard =
          gst_app_sink_try_pull_sample (GST_APP_SINK (sink), 2 * GST_SECOND);
      if (!discard)
        g_error ("no sample produced before flush-without-EOS");
      gst_sample_unref (discard);
      if (!gst_element_send_event (pipe, gst_event_new_flush_start ())
          || !gst_element_send_event (pipe, gst_event_new_flush_stop (FALSE)))
        g_error ("flush-without-EOS failed");
      while ((discard = gst_app_sink_try_pull_sample (GST_APP_SINK (sink), 0)))
        gst_sample_unref (discard);
    }

    for (unsigned j = 0; j < FRAMES; ++j) {
      GstBuffer *b = gst_buffer_new_allocate (NULL, WIDTH * HEIGHT * 3 / 2, NULL);
      gst_buffer_memset (b, 0, 24 + 3 * j + burst, WIDTH * HEIGHT);
      gst_buffer_memset (b, WIDTH * HEIGHT, 128, WIDTH * HEIGHT / 2);
      GST_BUFFER_PTS (b) = timestamp (burst * FRAMES + j);
      if (gst_app_src_push_buffer (GST_APP_SRC (src), b) != GST_FLOW_OK)
        g_error ("push failed");
    }

    if (!gst_element_send_event (pipe, gst_event_new_eos ()))
      g_error ("drain failed");
    GstMessage *msg = gst_bus_timed_pop_filtered (bus, 5 * GST_SECOND,
        GST_MESSAGE_ERROR | GST_MESSAGE_EOS);
    if (!msg)
      g_error ("EOS timed out on burst %u", burst);
    if (GST_MESSAGE_TYPE (msg) == GST_MESSAGE_ERROR) {
      gst_message_parse_error (msg, &error, NULL);
      g_error ("burst %u: %s", burst, error->message);
    }
    gst_message_unref (msg);

    unsigned count = 0;
    GstSample *sample;
    while ((sample = gst_app_sink_try_pull_sample (GST_APP_SINK (sink), 0))) {
      GstBuffer *b = gst_sample_get_buffer (sample);
      GstClockTime t = gst_segment_to_stream_time (gst_sample_get_segment (sample),
          GST_FORMAT_TIME, GST_BUFFER_PTS (b));
      if (!GST_CLOCK_TIME_IS_VALID (t) ||
          ABS (GST_CLOCK_DIFF (timestamp (burst * FRAMES + count), t)) > GST_USECOND)
        g_error ("bad PTS at burst %u frame %u", burst, count);
      if (!count && GST_BUFFER_FLAG_IS_SET (b, GST_BUFFER_FLAG_DELTA_UNIT))
        g_error ("burst %u started on a delta frame", burst);
      GstMapInfo map;
      if (!gst_buffer_map (b, &map, GST_MAP_READ))
        g_error ("map failed");
      if (!count && !has_keyframe_headers (map.data, map.size, is_hevc))
        g_error ("burst %u frame 0 missing SPS/PPS/IDR NALUs", burst);
      if (fwrite (map.data, 1, map.size, out) != map.size)
        g_error ("write failed");
      gst_buffer_unmap (b, &map);
      if (held)
        gst_sample_unref (held);
      held = sample;
      count++;
    }
    if (count != FRAMES)
      g_error ("burst %u: got %u of %u frames", burst, count, FRAMES);
  }
  if (held)
    gst_sample_unref (held);
  gst_element_set_state (pipe, GST_STATE_NULL);
  gst_object_unref (bus);
  gst_object_unref (src);
  gst_object_unref (sink);
  gst_object_unref (pipe);
  return fclose (out) != 0;
}
