; ukanren.scm - microKanren, a minimal relational (logic) programming core,
; following Hemann & Friedman, "microKanren: A Minimal Functional Core for
; Relational Programming" (2013).
;
; Run:  ./skeme examples/ukanren.scm
;
; Style notes (Skeme quirks this file works around):
;  * Skeme has no macros, so the paper's Zzz, conj+, disj+, fresh and run
;    macros become procedures: zzz takes a thunk that makes the goal, conj+
;    and disj+ take any number of goals, and fresh is written as nested
;    call/fresh. Wrap every recursive call to a relation in zzz, or the
;    goal recurses forever while being built.
;  * take is tail-recursive (accumulate, then reverse): a non-tail version
;    recurses once per answer and overflows the VM stack after a few
;    thousand answers.

;; ---- variables and substitutions ----

; a logic variable is a one-element vector holding its index
(define (var c) (vector c))
(define (var? x) (vector? x))
(define (var=? x1 x2) (= (vector-ref x1 0) (vector-ref x2 0)))

; the first pair in alist l whose car satisfies p, or #f
(define (assp p l)
  (cond ((null? l) #f)
        ((p (car (car l))) (car l))
        (else (assp p (cdr l)))))

(define (walk u s)
  (let ((pr (and (var? u) (assp (lambda (v) (var=? u v)) s))))
    (if pr (walk (cdr pr) s) u)))

(define (ext-s x v s) (cons (cons x v) s))

(define (unify u v s)
  (let ((u (walk u s)) (v (walk v s)))
    (cond
      ((and (var? u) (var? v) (var=? u v)) s)
      ((var? u) (ext-s u v s))
      ((var? v) (ext-s v u s))
      ((and (pair? u) (pair? v))
       (let ((s (unify (car u) (car v) s)))
         (and s (unify (cdr u) (cdr v) s))))
      (else (and (eqv? u v) s)))))

;; ---- streams ----
; A stream is '(), a pair (state . stream), or a thunk (an immature
; stream) that returns a stream when called.

(define mzero '())
(define (unit s/c) (cons s/c mzero))

(define (mplus $1 $2)
  (cond
    ((null? $1) $2)
    ((procedure? $1) (lambda () (mplus $2 ($1))))   ; swap: interleave
    (else (cons (car $1) (mplus (cdr $1) $2)))))

(define (bind $ g)
  (cond
    ((null? $) mzero)
    ((procedure? $) (lambda () (bind ($) g)))
    (else (mplus (g (car $)) (bind (cdr $) g)))))

;; ---- goals ----
; A goal takes a state (substitution . next-variable-index) to a stream.

(define (== u v)
  (lambda (s/c)
    (let ((s (unify u v (car s/c))))
      (if s (unit (cons s (cdr s/c))) mzero))))

(define (call/fresh f)
  (lambda (s/c)
    (let ((c (cdr s/c)))
      ((f (var c)) (cons (car s/c) (+ c 1))))))

(define (disj g1 g2) (lambda (s/c) (mplus (g1 s/c) (g2 s/c))))
(define (conj g1 g2) (lambda (s/c) (bind (g1 s/c) g2)))

(define empty-state (cons '() 0))

;; ---- the paper's macros, as procedures ----

; (zzz (lambda () goal)): delay building goal until the stream is pulled
(define (zzz make-goal)
  (lambda (s/c) (lambda () ((make-goal) s/c))))

(define (conj+ g . gs)
  (if (null? gs) g (conj g (apply conj+ gs))))

(define (disj+ g . gs)
  (if (null? gs) g (disj g (apply disj+ gs))))

;; ---- running and reifying ----

(define (pull $) (if (procedure? $) (pull ($)) $))

; the first n states of stream $ (all of them if n is #f)
(define (take n $)
  (define (loop n $ acc)
    (if (and n (= n 0))
        (reverse acc)
        (let (($ (pull $)))
          (if (null? $)
              (reverse acc)
              (loop (and n (- n 1)) (cdr $) (cons (car $) acc))))))
  (loop n $ '()))

(define (walk* v s)
  (let ((v (walk v s)))
    (cond ((var? v) v)
          ((pair? v) (cons (walk* (car v) s) (walk* (cdr v) s)))
          (else v))))

(define (reify-name n)
  (string->symbol (string-append "_." (number->string n))))

(define (reify-s v s)
  (let ((v (walk v s)))
    (cond ((var? v) (cons (cons v (reify-name (length s))) s))
          ((pair? v) (reify-s (cdr v) (reify-s (car v) s)))
          (else s))))

; the value of the first variable created, fresh variables named _.0, _.1 ...
(define (reify-1st s/c)
  (let ((v (walk* (var 0) (car s/c))))
    (walk* v (reify-s v '()))))

; (run n (lambda (q) goal)): up to n answers for q (all of them if n is #f)
(define (run n f)
  (map reify-1st (take n ((call/fresh f) empty-state))))

;; ---- example relations ----

(define (fives x) (disj (== x 5) (zzz (lambda () (fives x)))))
(define (sixes x) (disj (== x 6) (zzz (lambda () (sixes x)))))

; l appended to s is out
(define (appendo l s out)
  (disj
    (conj (== '() l) (== s out))
    (call/fresh (lambda (a)
      (call/fresh (lambda (d)
        (call/fresh (lambda (res)
          (conj+ (== (cons a d) l)
                 (== (cons a res) out)
                 (zzz (lambda () (appendo d s res))))))))))))

; x is an element of l
(define (membero x l)
  (call/fresh (lambda (a)
    (call/fresh (lambda (d)
      (conj (== (cons a d) l)
            (disj (== x a)
                  (zzz (lambda () (membero x d))))))))))

;; ---- demos ----

(define (show label v)
  (display label) (display " => ") (display v) (newline))

(show "(== q 5)"
      (run #f (lambda (q) (== q 5))))

(show "q is 5 or 6, forever (first 6)"
      (run 6 (lambda (q) (disj (fives q) (sixes q)))))

(show "a fresh variable"
      (run #f (lambda (q) (call/fresh (lambda (x) (== q (list x x)))))))

(show "(appendo '(1 2) '(3 4) q)"
      (run #f (lambda (q) (appendo '(1 2) '(3 4) q))))

(show "(appendo q '(4) '(1 2 3 4))"
      (run #f (lambda (q) (appendo q '(4) '(1 2 3 4)))))

(show "every x, y with (appendo x y '(1 2 3))"
      (run #f (lambda (q)
        (call/fresh (lambda (x)
          (call/fresh (lambda (y)
            (conj (== q (list x y))
                  (appendo x y '(1 2 3))))))))))

(show "members of (a b c) that are also in (c d a)"
      (run #f (lambda (q) (conj (membero q '(a b c)) (membero q '(c d a))))))

(show "count of 20000 answers from fives/sixes"
      (length (run 20000 (lambda (q) (disj (fives q) (sixes q))))))
