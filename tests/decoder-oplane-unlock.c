/* Jetson regression test for OUTPUT-plane unlock deadlocks on nvv4l2decoder
 * and mid-stream flush on nvv4l2h264enc. Run with a timeout:
 * cc -O2 decoder-oplane-unlock.c $(pkg-config --cflags --libs gstreamer-app-1.0 gstreamer-video-1.0) -o oplane-test
 * timeout 30 ./oplane-test
 */
#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <gst/video/video.h>
#include <stdio.h>

enum { WIDTH = 1280, HEIGHT = 720, ITERS = 20 };

static void
generate_h264_clip (const char *path)
{
  gchar *desc = g_strdup_printf (
      "videotestsrc num-buffers=120 is-live=false ! "
      "video/x-raw,format=NV12,width=%d,height=%d,framerate=15/1 ! "
      "nvvidconv ! video/x-raw(memory:NVMM),format=NV12 ! "
      "nvv4l2h264enc bitrate=2000000 iframeinterval=30 insert-sps-pps=true ! "
      "h264parse ! qtmux ! filesink location=%s",
      WIDTH, HEIGHT, path);
  GError *error = NULL;
  GstElement *pipe = gst_parse_launch (desc, &error);
  g_free (desc);
  if (error || !pipe)
    g_error ("clip gen parse: %s", error ? error->message : "no pipeline");
  GstBus *bus = gst_element_get_bus (pipe);
  if (gst_element_set_state (pipe, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
    g_error ("clip gen start failed");
  GstMessage *msg = gst_bus_timed_pop_filtered (bus, 10 * GST_SECOND,
      GST_MESSAGE_ERROR | GST_MESSAGE_EOS);
  if (!msg || GST_MESSAGE_TYPE (msg) == GST_MESSAGE_ERROR)
    g_error ("clip gen failed");
  gst_message_unref (msg);
  gst_element_set_state (pipe, GST_STATE_NULL);
  gst_object_unref (bus);
  gst_object_unref (pipe);
}

static void
test_decoder_downstream_eos (const char *clip_path)
{
  for (unsigned i = 0; i < ITERS; ++i) {
    gchar *desc = g_strdup_printf (
        "filesrc location=%s ! qtdemux ! h264parse ! nvv4l2decoder ! "
        "nvvidconv ! video/x-raw(memory:NVMM),width=640,height=360,format=NV12 ! "
        "videorate drop-only=true ! video/x-raw(memory:NVMM),framerate=6/1 ! "
        "nvvidconv ! video/x-raw,format=I420 ! identity eos-after=12 ! "
        "fakesink sync=false",
        clip_path);
    GError *error = NULL;
    GstElement *pipe = gst_parse_launch (desc, &error);
    g_free (desc);
    if (error || !pipe)
      g_error ("dec parse: %s", error ? error->message : "no pipeline");
    GstBus *bus = gst_element_get_bus (pipe);
    if (gst_element_set_state (pipe, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
      g_error ("dec start failed on iter %u", i);
    GstMessage *msg = gst_bus_timed_pop_filtered (bus, 5 * GST_SECOND,
        GST_MESSAGE_ERROR | GST_MESSAGE_EOS);
    if (!msg)
      g_error ("decoder hung waiting for EOS on iter %u", i);
    if (GST_MESSAGE_TYPE (msg) == GST_MESSAGE_ERROR) {
      gst_message_parse_error (msg, &error, NULL);
      g_error ("dec error on iter %u: %s", i, error->message);
    }
    gst_message_unref (msg);
    gst_element_set_state (pipe, GST_STATE_NULL);
    gst_object_unref (bus);
    gst_object_unref (pipe);
  }
  printf ("decoder-downstream-eos: %u/%u PASS\n", ITERS, ITERS);
}

static void
test_encoder_midstream_flush (void)
{
  gchar *desc = g_strdup_printf (
      "appsrc name=in format=time caps=video/x-raw,format=NV12,width=640,"
      "height=360,framerate=30/1 ! nvvidconv ! video/x-raw(memory:NVMM) ! "
      "nvv4l2h264enc bitrate=1000000 insert-sps-pps=true copy-timestamp=true ! "
      "appsink name=out sync=false async=false wait-on-eos=false");
  GError *error = NULL;
  GstElement *pipe = gst_parse_launch (desc, &error);
  g_free (desc);
  if (error || !pipe)
    g_error ("enc parse: %s", error ? error->message : "no pipeline");
  GstElement *src = gst_bin_get_by_name (GST_BIN (pipe), "in");
  GstElement *sink = gst_bin_get_by_name (GST_BIN (pipe), "out");
  GstBus *bus = gst_element_get_bus (pipe);
  if (gst_element_set_state (pipe, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
    g_error ("enc start failed");

  for (unsigned round = 0; round < 3; ++round) {
    if (round > 0) {
      if (!gst_element_send_event (pipe, gst_event_new_flush_start ()) ||
          !gst_element_send_event (pipe, gst_event_new_flush_stop (TRUE)))
        g_error ("midstream flush failed on round %u", round);
    }
    for (unsigned f = 0; f < 15; ++f) {
      GstBuffer *b = gst_buffer_new_allocate (NULL, 640 * 360 * 3 / 2, NULL);
      gst_buffer_memset (b, 0, 32 + f + round * 10, 640 * 360);
      gst_buffer_memset (b, 640 * 360, 128, 640 * 360 / 2);
      GST_BUFFER_PTS (b) = gst_util_uint64_scale_round (f, GST_SECOND, 30);
      if (gst_app_src_push_buffer (GST_APP_SRC (src), b) != GST_FLOW_OK)
        g_error ("enc push failed round %u frame %u", round, f);
    }
    /* Pull at least one encoded frame to prove the encoder is producing output. */
    GstSample *s = gst_app_sink_try_pull_sample (GST_APP_SINK (sink), 3 * GST_SECOND);
    if (!s)
      g_error ("enc produced no sample on round %u", round);
    gst_sample_unref (s);
    while ((s = gst_app_sink_try_pull_sample (GST_APP_SINK (sink), 0)))
      gst_sample_unref (s);
  }

  if (!gst_element_send_event (pipe, gst_event_new_eos ()))
    g_error ("enc eos failed");
  GstMessage *msg = gst_bus_timed_pop_filtered (bus, 5 * GST_SECOND,
      GST_MESSAGE_ERROR | GST_MESSAGE_EOS);
  if (!msg || GST_MESSAGE_TYPE (msg) == GST_MESSAGE_ERROR)
    g_error ("enc final EOS failed");
  gst_message_unref (msg);
  gst_element_set_state (pipe, GST_STATE_NULL);
  gst_object_unref (bus);
  gst_object_unref (src);
  gst_object_unref (sink);
  gst_object_unref (pipe);
  printf ("encoder-midstream-flush: PASS\n");
}

int
main (int argc, char **argv)
{
  gst_init (&argc, &argv);
  const char *clip = "/tmp/oplane_test_clip.mp4";
  generate_h264_clip (clip);
  test_decoder_downstream_eos (clip);
  test_encoder_midstream_flush ();
  remove (clip);
  return 0;
}
