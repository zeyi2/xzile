/* One connection per recording. The service offers '?' when available;
   'R' requests audio or 'V' video, 'S' stops it, disconnect cancels. A final status
   byte (0 or 1) after the @xzs lines distinguishes success from EOF. */
int speech_connect (const char *path, char request);
