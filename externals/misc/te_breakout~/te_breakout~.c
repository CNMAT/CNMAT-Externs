/*
  Written by John MacCallum, The Center for New Music and Audio Technologies,
  University of California, Berkeley.  Copyright (c) 2009, The Regents of
  the University of California (Regents).
  Permission to use, copy, modify, distribute, and distribute modified versions
  of this software and its documentation without fee and without a signed
  licensing agreement, is hereby granted, provided that the above copyright
  notice, this paragraph and the following two paragraphs appear in all copies,
  modifications, and distributions.

  IN NO EVENT SHALL REGENTS BE LIABLE TO ANY PARTY FOR DIRECT, INDIRECT,
  SPECIAL, INCIDENTAL, OR CONSEQUENTIAL DAMAGES, INCLUDING LOST PROFITS, ARISING
  OUT OF THE USE OF THIS SOFTWARE AND ITS DOCUMENTATION, EVEN IF REGENTS HAS
  BEEN ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

  REGENTS SPECIFICALLY DISCLAIMS ANY WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
  THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
  PURPOSE. THE SOFTWARE AND ACCOMPANYING DOCUMENTATION, IF ANY, PROVIDED
  HEREUNDER IS PROVIDED "AS IS". REGENTS HAS NO OBLIGATION TO PROVIDE
  MAINTENANCE, SUPPORT, UPDATES, ENHANCEMENTS, OR MODIFICATIONS.


  @@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@
  NAME: te_breakout~
  DESCRIPTION: A breakout object
  AUTHORS: John MacCallum
  COPYRIGHT_YEARS: 2009
  SVN_REVISION: $LastChangedRevision: 587 $
  VERSION 0.0: First try
  VERSION 1.0:  generalized to work with any object like bpf
  VERSION 1.1: sample-accurate beat events (function, control point, beat) are output as OSC from the rightmost outlet
  @@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@
*/

#include "ext.h"
#include "ext_obex.h"
#include "ext_obex_util.h"
#include "z_dsp.h"

#include <math.h>
#include <stdatomic.h>

#include "osc_bundle_s.h"
#include "osc_bundle_u.h"
#include "osc_message_u.h"

// timewarp~ publishes 5 buffers per function:
// 0: wrapped phase, 1: unwrapped (per segment) phase, 2: tempo, 3: control point number, 4: beat number
#define BKOUT_NUM_BUFFERS 5
#define BKOUT_BUF_PHASE 1
#define BKOUT_BUF_POINT 3
#define BKOUT_BUF_BEAT 4

// beats detected in the perform routine wait here until the clock outputs them.
// must be a power of 2.
#define BKOUT_QUEUE_SIZE 256

typedef struct _bkout_beat{
	long point;
	long beat;
} t_bkout_beat;

typedef struct _bkout{
	t_pxobject ob;
	t_symbol *name;
	long function;
	long numoutlets;
	// names of timewarp~'s shared buffers for this name/function, so that we
	// don't have to build them in the perform routine
	t_symbol *syms[BKOUT_NUM_BUFFERS];

	// beat detection state (audio thread only)
	int have_prev;
	double prev_phase;
	double prev_point;

	// single producer (audio thread) / single consumer (clock) queue
	t_bkout_beat queue[BKOUT_QUEUE_SIZE];
	atomic_ulong queue_head; // written by the audio thread
	atomic_ulong queue_tail; // written by the clock
	atomic_ulong dropped;

	void *clock;
	void *out_osc;
} t_bkout;

static t_class *bkout_class;

void bkout_free(t_bkout *x);
void bkout_assist(t_bkout *x, void *b, long m, long a, char *s);
t_max_err bkout_notify(t_bkout *x, t_symbol *s, t_symbol *msg, void *sender, void *data);
t_symbol *bkout_mangleName(t_symbol *name, int i, int fnum);
void bkout_updateSyms(t_bkout *x);
void bkout_tick(t_bkout *x);
void bkout_outputBeat(t_bkout *x, long point, long beat);
void *bkout_new(t_symbol *msg, short argc, t_atom *argv);

static void bkout_pushBeat(t_bkout *x, long point, long beat){
	unsigned long head = atomic_load_explicit(&x->queue_head, memory_order_relaxed);
	unsigned long tail = atomic_load_explicit(&x->queue_tail, memory_order_acquire);
	if(head - tail >= BKOUT_QUEUE_SIZE){
		atomic_fetch_add_explicit(&x->dropped, 1, memory_order_relaxed);
		return;
	}
	t_bkout_beat *b = x->queue + (head & (BKOUT_QUEUE_SIZE - 1));
	b->point = point;
	b->beat = beat;
	atomic_store_explicit(&x->queue_head, head + 1, memory_order_release);
}

static void bkout_detectBeats(t_bkout *x, double *phase, double *point, double *beat, long n){
	long i;
	for(i = 0; i < n; i++){
		double p = phase[i];
		double pt = point[i];
		// timewarp~ outputs the departure phase exactly at a control point, so landing
		// directly on a beat (e.g. starting playback at a control point) gives an integer phase.
		int onbeat = (p == floor(p));
		int isbeat = 0;
		if(!x->have_prev){
			// first sample after dsp starts: there's no previous sample to compare with,
			// so this is a beat only if we're sitting exactly on one
			isbeat = onbeat;
		}else if(pt == x->prev_point){
			if(p > x->prev_phase){
				// within a segment the phase moves forward continuously, so a beat is a
				// forward crossing of (or arrival at) an integer
				isbeat = floor(p) > floor(x->prev_phase);
			}else if(p < x->prev_phase){
				// time jumped backwards within the segment (e.g. playback restarted):
				// only a beat if we landed exactly on one.  scrubbing backwards doesn't produce beats.
				isbeat = onbeat;
			}
		}else if(pt > x->prev_point){
			// we moved into a later segment and the phase was reset to the departure phase
			// of the control point.  this is a beat if the phase landed on one (the same
			// test the timewarp~ display uses).
			int wrapped = (p - floor(p)) < (x->prev_phase - floor(x->prev_phase));
			if(x->prev_point < 1){
				// coming from before the first point (phase held at the first point's
				// arrival phase or .999), or from a muted/empty function (phase 0).  don't
				// use the integer part here, or unmuting mid-segment would look like a beat.
				isbeat = onbeat || wrapped;
			}else{
				isbeat = onbeat || wrapped || floor(p) != floor(x->prev_phase);
			}
		}else{
			// time jumped back to an earlier segment (e.g. playback restarted at the
			// first control point): only a beat if we landed exactly on one
			isbeat = onbeat;
		}
		// point 0 means we're before the first control point (or the function is
		// empty or muted), where there are no beats.
		if(isbeat && pt >= 1){
			bkout_pushBeat(x, (long)pt, (long)beat[i]);
		}
		x->prev_phase = p;
		x->prev_point = pt;
		x->have_prev = 1;
	}
}

void bkout_perform64(t_bkout *x, t_object *dsp64, double **ins, long numins, double **outs, long numouts, long vectorsize, long flags, void *userparam)
{
	double *bufs[BKOUT_NUM_BUFFERS];
	int i;
	for(i = 0; i < BKOUT_NUM_BUFFERS; i++){
		t_symbol *sym = x->syms[i];
		bufs[i] = sym ? (double *)(sym->s_thing) : NULL;
	}

	for(i = 0; i < numouts; i++){
		if(i < BKOUT_NUM_BUFFERS && bufs[i]){
			memcpy(outs[i], bufs[i], vectorsize * sizeof(double));
		}else{
			memset(outs[i], 0, vectorsize * sizeof(double));
		}
	}

	if(bufs[BKOUT_BUF_PHASE] && bufs[BKOUT_BUF_POINT] && bufs[BKOUT_BUF_BEAT]){
		unsigned long head = atomic_load_explicit(&x->queue_head, memory_order_relaxed);
		bkout_detectBeats(x, bufs[BKOUT_BUF_PHASE], bufs[BKOUT_BUF_POINT], bufs[BKOUT_BUF_BEAT], vectorsize);
		if(atomic_load_explicit(&x->queue_head, memory_order_relaxed) != head ||
		   atomic_load_explicit(&x->dropped, memory_order_relaxed)){
			clock_delay(x->clock, 0);
		}
	}else{
		// timewarp~ isn't there (yet); start fresh when it shows up
		x->have_prev = 0;
	}
}

void bkout_dsp64(t_bkout *x, t_object *dsp64, short *count, double samplerate, long maxvectorsize, long flags)
{
	x->have_prev = 0;
	object_method(dsp64, gensym("dsp_add64"), x, bkout_perform64, 0, NULL);
}

void bkout_tick(t_bkout *x){
	unsigned long tail = atomic_load_explicit(&x->queue_tail, memory_order_relaxed);
	unsigned long head = atomic_load_explicit(&x->queue_head, memory_order_acquire);
	while(tail != head){
		t_bkout_beat b = x->queue[tail & (BKOUT_QUEUE_SIZE - 1)];
		tail++;
		atomic_store_explicit(&x->queue_tail, tail, memory_order_release);
		bkout_outputBeat(x, b.point, b.beat);
		head = atomic_load_explicit(&x->queue_head, memory_order_acquire);
	}
	unsigned long dropped = atomic_exchange_explicit(&x->dropped, 0, memory_order_relaxed);
	if(dropped){
		object_warn((t_object *)x, "%lu beat%s dropped (too many beats before the scheduler could output them)",
			    dropped, dropped == 1 ? "" : "s");
	}
}

void bkout_outputBeat(t_bkout *x, long point, long beat){
	char address[64];
	snprintf(address, sizeof(address), "/info");

	t_osc_bndl_u *bndl = osc_bundle_u_alloc();
	t_osc_msg_u *msg = osc_message_u_alloc();
	osc_message_u_setAddress(msg, address);

	t_osc_bndl_u *nested_bndl = osc_bundle_u_alloc();

	t_osc_msg_u *function_msg = osc_message_u_alloc();
	osc_message_u_setAddress(function_msg, "/function");
	osc_message_u_appendInt32(function_msg, (int32_t)x->function);
	osc_bundle_u_addMsg(nested_bndl, function_msg);

	t_osc_msg_u *point_msg = osc_message_u_alloc();
	osc_message_u_setAddress(point_msg, "/point");
	osc_message_u_appendInt32(point_msg, (int32_t)point);
	osc_bundle_u_addMsg(nested_bndl, point_msg);

	t_osc_msg_u *beat_msg = osc_message_u_alloc();
	osc_message_u_setAddress(beat_msg, "/beat");
	osc_message_u_appendInt32(beat_msg, (int32_t)beat);
	osc_bundle_u_addMsg(nested_bndl, beat_msg);

	osc_message_u_appendBndl_u(msg, nested_bndl);
	osc_bundle_u_addMsg(bndl, msg);

	t_osc_bndl_s *sb = osc_bundle_u_serialize(bndl);
	if(sb){
		t_atom out[2];
		atom_setlong(out, osc_bundle_s_getLen(sb));
		atom_setlong(out + 1, (t_atom_long)osc_bundle_s_getPtr(sb));
		outlet_anything(x->out_osc, gensym("FullPacket"), 2, out);
		osc_bundle_s_deepFree(sb);
	}
	osc_bundle_u_free(bndl);
}

void bkout_free(t_bkout *x){
	dsp_free((t_pxobject *)x);
	if(x->clock){
		clock_unset(x->clock);
		object_free(x->clock);
		x->clock = NULL;
	}
}

void bkout_assist(t_bkout *x, void *b, long io, long index, char *s){
	if (io == ASSIST_OUTLET){
		if(index == x->numoutlets){
			sprintf(s, "(FullPacket) Beat info (function %ld)", x->function);
			return;
		}
		switch(index){
		case 0:
			sprintf(s, "Wrapped phase (function %ld)", x->function);
			break;
		case 1:
			sprintf(s, "Unwrapped phase (function %ld)", x->function);
			break;
		case 2:
			sprintf(s, "Instantaneous tempo in beats/second (function %ld)", x->function);
			break;
		case 3:
			sprintf(s, "Control point number (function %ld)", x->function);
			break;
		case 4:
			sprintf(s, "Beat Number (function %ld)", x->function);
			break;
		}
 	}else{
 		switch (index) {
 		case 0:
			sprintf(s, "Connect any of timewarp~'s signal outlets to this inlet");
 			break;
 		}
 	}
}

t_max_err bkout_notify(t_bkout *x, t_symbol *s, t_symbol *msg, void *sender, void *data){
	return 0;
}


t_symbol *bkout_mangleName(t_symbol *name, int i, int fnum){
	if(!name){
		return NULL;
	}
	char buf[256];
	snprintf(buf, sizeof(buf), "bkout_%s_%d_%d", name->s_name, i, fnum);
	return gensym(buf);
}

void bkout_updateSyms(t_bkout *x){
	int i;
	for(i = 0; i < BKOUT_NUM_BUFFERS; i++){
		x->syms[i] = bkout_mangleName(x->name, i, (int)x->function);
	}
	x->have_prev = 0;
}

t_max_err bkout_name_set(t_bkout *x, void *attr, long argc, t_atom *argv){
	if(argc && argv && atom_gettype(argv) == A_SYM){
		x->name = atom_getsym(argv);
		bkout_updateSyms(x);
	}
	return MAX_ERR_NONE;
}

t_max_err bkout_function_set(t_bkout *x, void *attr, long argc, t_atom *argv){
	if(argc && argv){
		x->function = atom_getlong(argv);
		bkout_updateSyms(x);
	}
	return MAX_ERR_NONE;
}

/**************************************************
Object and instance creation functions.
**************************************************/

void *bkout_new(t_symbol *msg, short argc, t_atom *argv){
	t_bkout *x;

	if(x = (t_bkout *)object_alloc(bkout_class)){
		dsp_setup((t_pxobject *)x, 0);
		x->name = NULL;
		x->function = 0;
		x->numoutlets = 0;
		x->clock = NULL;
		x->have_prev = 0;
		x->prev_phase = 0.;
		x->prev_point = 0.;
		atomic_init(&x->queue_head, 0);
		atomic_init(&x->queue_tail, 0);
		atomic_init(&x->dropped, 0);
		bkout_updateSyms(x);

		attr_args_process(x, argc, argv);
		if(x->name == NULL){
			object_error((t_object *)x, "you must supply a name");
			object_free(x);
			return NULL;
		}
		if(x->numoutlets < 0){
			x->numoutlets = 0;
		}

		x->clock = clock_new(x, (method)bkout_tick);

		// outlets are created right to left, so make the beat outlet first so that
		// it is the rightmost one
		x->out_osc = outlet_new(x, NULL);
		int i;
		for(i = 0; i < x->numoutlets; i++){
			outlet_new(x, "signal");
		}

		x->ob.z_misc = Z_PUT_LAST;

		return x;
	}
	return NULL;
}

int main(void){
	t_class *c = class_new("te_breakout~", (method)bkout_new, (method)bkout_free, sizeof(t_bkout), 0L, A_GIMME, 0);

	class_dspinit(c);

	class_addmethod(c, (method)bkout_dsp64, "dsp64", A_CANT, 0);
	class_addmethod(c, (method)bkout_notify, "notify", A_CANT, 0);
	class_addmethod(c, (method)bkout_assist, "assist", A_CANT, 0);

	CLASS_ATTR_SYM(c, "name", 0, t_bkout, name);
	CLASS_ATTR_ACCESSORS(c, "name", NULL, bkout_name_set);
	CLASS_ATTR_LONG(c, "function", 0, t_bkout, function);
	CLASS_ATTR_ACCESSORS(c, "function", NULL, bkout_function_set);
	CLASS_ATTR_LONG(c, "numoutlets", 0, t_bkout, numoutlets);

	class_register(CLASS_BOX, c);
	bkout_class = c;

	common_symbols_init();

	return 0;
}
