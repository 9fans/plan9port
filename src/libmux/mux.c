/* Copyright (C) 2003-2006 Russ Cox, Massachusetts Institute of Technology */
/* See COPYRIGHT */

/*
 * Generic RPC packet multiplexor.  Inspired by but not derived from
 * Plan 9 kernel.  Originally developed as part of Tra, later used in
 * libnventi, and then finally split out into a generic library.
 */

#include <u.h>
#include <libc.h>
#include <mux.h>

static int gettag(Mux*, Muxrpc*);
static void puttag(Mux*, Muxrpc*);
static void enqueue(Mux*, Muxrpc*);
static void dequeue(Mux*, Muxrpc*);
static void endflush(Mux*, Muxrpc*, int);
static void* muxwait(Mux*, Muxrpc*);

/* r->p of an rpc whose request was flushed before its reply came */
static uchar flushedmark;
#define FLUSHED ((void*)&flushedmark)

void
muxinit(Mux *mux)
{
	memset(&mux->lk, 0, sizeof(Mux)-offsetof(Mux, lk));
	mux->tagrend.l = &mux->lk;
	mux->rpcfork.l = &mux->lk;
	mux->sleep.next = &mux->sleep;
	mux->sleep.prev = &mux->sleep;
}

static Muxrpc*
allocmuxrpc(Mux *mux)
{
	Muxrpc *r;

	/* must malloc because stack could be private */
	r = mallocz(sizeof(Muxrpc), 1);
	if(r == nil){
		werrstr("mallocz: %r");
		return nil;
	}
	r->mux = mux;
	r->r.l = &mux->lk;
	r->waiting = 1;

	return r;
}

static int
tagmuxrpc(Muxrpc *r, void *tx)
{
	int tag;
	Mux *mux;

	mux = r->mux;
	/* assign the tag, add selves to response queue */
	qlock(&mux->lk);
	tag = gettag(mux, r);
/*print("gettag %p %d\n", r, tag); */
	enqueue(mux, r);
	qunlock(&mux->lk);

	/* actually send the packet */
	if(tag < 0 || mux->settag(mux, tx, tag) < 0 || _muxsend(mux, tx) < 0){
		werrstr("settag/send tag %d: %r", tag);
		fprint(2, "%r\n");
		qlock(&mux->lk);
		dequeue(mux, r);
		endflush(mux, r, 0);
		puttag(mux, r);
		qunlock(&mux->lk);
		return -1;
	}
	qlock(&mux->lk);
	r->sent = 1;
	qunlock(&mux->lk);
	return 0;
}

void
muxmsgandqlock(Mux *mux, void *p)
{
	int tag;
	Muxrpc *r2;

	tag = mux->gettag(mux, p) - mux->mintag;
/*print("mux tag %d\n", tag); */
	qlock(&mux->lk);
	/* hand packet to correct sleeper */
	if(tag < 0 || tag >= mux->mwait){
		fprint(2, "%s: bad rpc tag %ux\n", argv0, tag);
		/* must leak packet! don't know how to free it! */
		return;
	}
	r2 = mux->wait[tag];
	if(r2 == nil || r2->prev == nil){
		fprint(2, "%s: bad rpc tag %ux (no one waiting on that tag)\n", argv0, tag);
		/* must leak packet! don't know how to free it! */
		return;
	}
	r2->p = p;
	dequeue(mux, r2);
	rwakeup(&r2->r);
	endflush(mux, r2, 1);
}

void
electmuxer(Mux *mux)
{
	Muxrpc *rpc;

	/* if there is anyone else sleeping, wake them to mux */
	for(rpc=mux->sleep.next; rpc != &mux->sleep; rpc = rpc->next){
		if(!rpc->async){
			mux->muxer = rpc;
			rwakeup(&rpc->r);
			return;
		}
	}
	mux->muxer = nil;
}

void*
muxrpc(Mux *mux, void *tx)
{
	return muxrpcid(mux, tx, nil);
}

/*
 * Like muxrpc, but the rpc is known as id while it waits,
 * so that another thread can muxflush it.
 */
void*
muxrpcid(Mux *mux, void *tx, void *id)
{
	Muxrpc *r;

	if((r = allocmuxrpc(mux)) == nil)
		return nil;
	r->id = id;
	if(tagmuxrpc(r, tx) < 0)
		return nil;
	return muxwait(mux, r);
}

static void*
muxwait(Mux *mux, Muxrpc *r)
{
	void *p;

	qlock(&mux->lk);
	/* wait for our packet */
	while(mux->muxer && mux->muxer != r && !r->p)
		rsleep(&r->r);

	/* if not done, there's no muxer: start muxing */
	if(!r->p){
		if(mux->muxer != nil && mux->muxer != r)
			abort();
		mux->muxer = r;
		while(!r->p){
			qunlock(&mux->lk);
			_muxrecv(mux, 1, &p);
			if(p == nil){
				/* eof -- just give up and pass the buck */
				qlock(&mux->lk);
				dequeue(mux, r);
				break;
			}
			muxmsgandqlock(mux, p);
		}
		electmuxer(mux);
	}
	p = r->p;
	endflush(mux, r, 1);	/* only at eof: the reply never came */
	if(r->flushedby != nil)
		r->done = 1;	/* the end of the flush frees the tag */
	else
		puttag(mux, r);
	qunlock(&mux->lk);
	if(p == FLUSHED){
		werrstr("interrupted");
		return nil;
	}
	if(p == nil)
		werrstr("unexpected eof");
	return p;
}

/*
 * Flush the rpc known as id, as in flush(5): send the message
 * that mkflush(arg, tag) makes for the rpc's tag and wait for its
 * reply, which muxflush returns.  The flushed rpc fails with
 * "interrupted", unless its own reply arrived first.  Either way,
 * its tag is not reused until the flush is over.
 */
void*
muxflush(Mux *mux, void *id, void *(*mkflush)(void*, uint), void *arg)
{
	int i;
	Muxrpc *old, *r, *w;
	void *tx, *p;

	if((r = allocmuxrpc(mux)) == nil)
		return nil;
	qlock(&mux->lk);
	old = nil;
	for(i=0; i<mux->mwait; i++){
		w = mux->wait[i];
		if(w && w->id == id && w->sent && !w->async && !w->done
		&& w->p == nil && w->flushedby == nil){
			old = w;
			break;
		}
	}
	tx = nil;
	if(old == nil)
		werrstr("no rpc to flush");
	else
		tx = mkflush(arg, old->tag);
	if(tx == nil){
		qunlock(&mux->lk);
		free(r);
		return nil;
	}
	old->flushedby = r;
	r->flushing = old;
	qunlock(&mux->lk);
	if(tagmuxrpc(r, tx) < 0){
		free(tx);
		return nil;
	}
	p = muxwait(mux, r);
	free(tx);
	return p;
}

/*
 * The flush rpc r is over.  If its message reached the server
 * (sent), the flushed rpc gets no reply of its own after this:
 * finish it with FLUSHED.  If its owner already returned, its
 * tag is free only now.  Called with mux->lk held.
 */
static void
endflush(Mux *mux, Muxrpc *r, int sent)
{
	Muxrpc *old;

	if((old = r->flushing) == nil)
		return;
	r->flushing = nil;
	old->flushedby = nil;
	if(old->done)
		puttag(mux, old);
	else if(sent && old->p == nil){
		old->p = FLUSHED;
		dequeue(mux, old);
		rwakeup(&old->r);
	}
}

Muxrpc*
muxrpcstart(Mux *mux, void *tx)
{
	int tag;
	Muxrpc *r;

	if((r = allocmuxrpc(mux)) == nil)
		return nil;
	r->async = 1;
	if((tag = tagmuxrpc(r, tx)) < 0)
		return nil;
	return r;
}

int
muxrpccanfinish(Muxrpc *r, void **vp)
{
	void *p;
	Mux *mux;
	int ret;

	mux = r->mux;
	qlock(&mux->lk);
	ret = 1;
	if(!r->p && !mux->muxer){
		mux->muxer = r;
		while(!r->p){
			qunlock(&mux->lk);
			p = nil;
			if(!_muxrecv(mux, 0, &p))
				ret = 0;
			if(p == nil){
				qlock(&mux->lk);
				break;
			}
			muxmsgandqlock(mux, p);
		}
		electmuxer(mux);
	}
	p = r->p;
	if(p)
		puttag(mux, r);
	qunlock(&mux->lk);
	*vp = p;
	return ret;
}

static void
enqueue(Mux *mux, Muxrpc *r)
{
	r->next = mux->sleep.next;
	r->prev = &mux->sleep;
	r->next->prev = r;
	r->prev->next = r;
}

static void
dequeue(Mux *mux, Muxrpc *r)
{
	if(r->prev == nil)	/* not queued */
		return;
	r->next->prev = r->prev;
	r->prev->next = r->next;
	r->prev = nil;
	r->next = nil;
}

static int
gettag(Mux *mux, Muxrpc *r)
{
	int i, mw;
	Muxrpc **w;

	for(;;){
		/* wait for a free tag */
		while(mux->nwait == mux->mwait){
			if(mux->mwait < mux->maxtag-mux->mintag){
				mw = mux->mwait;
				if(mw == 0)
					mw = 1;
				else
					mw <<= 1;
				w = realloc(mux->wait, mw*sizeof(w[0]));
				if(w == nil)
					return -1;
				memset(w+mux->mwait, 0, (mw-mux->mwait)*sizeof(w[0]));
				mux->wait = w;
				mux->freetag = mux->mwait;
				mux->mwait = mw;
				break;
			}
			rsleep(&mux->tagrend);
		}

		i=mux->freetag;
		if(mux->wait[i] == 0)
			goto Found;
		for(; i<mux->mwait; i++)
			if(mux->wait[i] == 0)
				goto Found;
		for(i=0; i<mux->freetag; i++)
			if(mux->wait[i] == 0)
				goto Found;
		/* should not fall out of while without free tag */
		fprint(2, "libfs: nwait botch\n");
		abort();
	}

Found:
	mux->nwait++;
	mux->wait[i] = r;
	r->tag = i+mux->mintag;
	return r->tag;
}

static void
puttag(Mux *mux, Muxrpc *r)
{
	int i;

	i = r->tag - mux->mintag;
	assert(mux->wait[i] == r);
	mux->wait[i] = nil;
	mux->nwait--;
	mux->freetag = i;
	rwakeup(&mux->tagrend);
	free(r);
}
