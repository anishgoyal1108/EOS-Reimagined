#ifndef EOSR_CORE_I_RUN_CALLBACK_H
#define EOSR_CORE_I_RUN_CALLBACK_H

namespace eosr {

class frame_result;

class i_run_callback {
public:
    virtual ~i_run_callback() = default;

    // Per-tick housekeeping. Return value is advisory (most interfaces return false).
    virtual bool cb_run_frame() = 0;

    // True when a queued result may be delivered; callback_manager keeps owning it.
    virtual bool run_callbacks(frame_result& result) = 0;

    // Frees only what this interface put into the payload; callback_manager destroys the result itself.
    virtual void free_callback(frame_result& result) = 0;
};

} // namespace eosr

#endif
